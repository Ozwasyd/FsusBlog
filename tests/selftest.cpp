import std;
import fsus.types;
import fsus.resources;
import fsus.sys;
import fsus.crypto;
import fsus.json;
import fsus.zip;
import fsus.image;
import fsus.js;
import fsus.lua;
import fsus.v1_crypto;
import fsus.redis;
import fsus.markdown;
import fsus.aeds;
import fsus.contracts;
import fsus.pg;
import fsus.http;
import fsus.http2.frames;
import fsus.http2.hpack;
import fsus.http2.ingress;
import fsus.http2.connection;
import fsus.http2.output;
import fsus.quic.wire;
import fsus.quic.crypto;
import fsus.quic.tls;
import fsus.quic.connection;
import fsus.http3.qpack;
import fsus.http3.connection;
import fsus.server.context;
import fsus.server.domains;

using namespace fsus;

namespace {

void check(bool cond, std::string_view msg) {
    if (!cond) {
        throw std::runtime_error(std::format("SELFTEST FAILED: {}", msg));
    }
}

std::span<const std::uint8_t> as_bytes(std::string_view s) noexcept {
    return std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(s.data()), s.size());
}

bool ascii_iequals(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i) {
        char ca = (a[i] >= 'A' && a[i] <= 'Z') ? static_cast<char>(a[i] - 'A' + 'a') : a[i];
        char cb = (b[i] >= 'A' && b[i] <= 'Z') ? static_cast<char>(b[i] - 'A' + 'a') : b[i];
        if (ca != cb) return false;
    }
    return true;
}

std::span<const std::uint8_t> resp_body_span(const http::Response& r) noexcept {
    return r.shared_body.empty() ? std::span<const std::uint8_t>(r.owned_body) : r.shared_body;
}

std::optional<std::string_view> resp_header(const http::Response& r, std::string_view name) noexcept {
    for (const auto& h : r.headers) {
        if (ascii_iequals(h.name, name)) return h.value;
    }
    return std::nullopt;
}

// Helper for raw HTTP/1.1 loopback requests using pure-std sys::BlockingSocket
struct RawHttpResult {
    int status = 0;
    std::vector<std::pair<std::string, std::string>> headers;
    std::vector<std::uint8_t> body;

    [[nodiscard]] std::optional<std::string_view> header(std::string_view name) const noexcept {
        for (const auto& [k, v] : headers) {
            if (ascii_iequals(k, name)) return v;
        }
        return std::nullopt;
    }
};

RawHttpResult read_loopback_response(sys::BlockingSocket& sock, std::string_view method) {
    std::string hdr_buf;
    hdr_buf.reserve(512);
    while (hdr_buf.size() < 65536) {
        std::uint8_t b = 0;
        sock.read_exact(std::span<std::uint8_t>(&b, 1));
        hdr_buf.push_back(static_cast<char>(b));
        if (hdr_buf.size() >= 4 && hdr_buf.ends_with("\r\n\r\n")) break;
    }
    check(hdr_buf.ends_with("\r\n\r\n"), "HTTP loopback response header framing");

    RawHttpResult out;
    std::size_t pos = 0;
    auto line_end = hdr_buf.find("\r\n");
    std::string_view status_line(hdr_buf.data(), line_end);
    auto sp1 = status_line.find(' ');
    check(sp1 != std::string_view::npos, "HTTP status line space");
    auto sp2 = status_line.find(' ', sp1 + 1);
    std::string_view code_sv = (sp2 == std::string_view::npos)
        ? status_line.substr(sp1 + 1)
        : status_line.substr(sp1 + 1, sp2 - sp1 - 1);
    int code = 0;
    auto [cp, ec] = std::from_chars(code_sv.data(), code_sv.data() + code_sv.size(), code);
    check(ec == std::errc{} && cp == code_sv.data() + code_sv.size(), "HTTP status parse");
    out.status = code;

    pos = line_end + 2;
    std::size_t content_length = 0;
    while (pos < hdr_buf.size()) {
        auto nl = hdr_buf.find("\r\n", pos);
        if (nl == std::string::npos || nl == pos) break;
        std::string_view line(hdr_buf.data() + pos, nl - pos);
        auto colon = line.find(':');
        if (colon != std::string_view::npos) {
            std::string_view k = line.substr(0, colon);
            std::string_view v = line.substr(colon + 1);
            while (!v.empty() && (v.front() == ' ' || v.front() == '\t')) v.remove_prefix(1);
            out.headers.emplace_back(std::string(k), std::string(v));
            if (ascii_iequals(k, "Content-Length")) {
                std::size_t cl = 0;
                (void)std::from_chars(v.data(), v.data() + v.size(), cl);
                content_length = cl;
            }
        }
        pos = nl + 2;
    }
    if (content_length > 0 && method != "HEAD") {
        out.body.resize(content_length);
        sock.read_exact(out.body);
    }
    return out;
}

RawHttpResult http_loopback_request(
    std::uint16_t port,
    std::string_view method,
    std::string_view path,
    std::string_view extra_headers = {}) {
    auto sock = sys::BlockingSocket::connect_tcp("127.0.0.1", port, 5000);
    std::string req = std::format(
        "{} {} HTTP/1.1\r\nHost: 127.0.0.1:{}\r\nConnection: close\r\n{}\r\n",
        method, path, port, extra_headers);
    sock.write_all(std::span<const std::uint8_t>(
        reinterpret_cast<const std::uint8_t*>(req.data()), req.size()));

    return read_loopback_response(sock, method);
}

void test_aeds_and_wire() {
    check(wire::known(wire::FrameType::ArticleList), "known(ArticleList)");
    check(wire::known(wire::FrameType::PublicSearchResult), "known(PublicSearchResult)");
    check(!wire::known(static_cast<wire::FrameType>(65534)), "!known(65534)");

    auto empty_ok = wire::Aeds::encode_empty_success();
    auto empty_view = wire::Aeds::empty_success_frame_view();
    check(crypto::fixed_time_equals(empty_ok, empty_view), "Pre-baked EmptySuccess frame view parity");
    auto ok_pay = wire::Aeds::decode(empty_view, wire::FrameType::EmptySuccess);
    check(ok_pay.size() == 4 && ok_pay[0] == 1, "EmptySuccess decode");

    // In-place single-buffer Writer::for_aeds_frame + Aeds::seal_writer
    wire::Writer w = wire::Writer::for_aeds_frame(32);
    w.i32(99);
    w.text("in-place-aeds", 64);
    auto framed = wire::Aeds::seal_writer(std::move(w), wire::FrameType::Draft);
    auto dec_pay = wire::Aeds::decode(framed, wire::FrameType::Draft);
    wire::Reader dr(dec_pay);
    check(dr.i32() == 99 && dr.text(64) == "in-place-aeds", "In-place AEDS seal_writer parity");
    dr.finish();

    wire::Draft d{42, 7, "C++23 Modules", "Zero external libraries.", true};
    auto frame = wire::Aeds::encode_record(d);
    auto d2 = wire::Aeds::decode_record<wire::Draft>(frame);
    check(d == d2, "Draft roundtrip");

    // V2.1.0 AdminArticleTrashPurge records, CommentAuthorWireView badge & unified AuthLoginFlow admin frame
    {
        wire::AdminArticleTrashPurgePreview prev{9, 1, wire::ArticleTrashPurgeDisposition::HardDelete, 0, "Trashed Title"};
        auto pf = wire::Aeds::encode_record(prev);
        check(wire::Aeds::decode_record<wire::AdminArticleTrashPurgePreview>(pf) == prev, "TrashPurgePreview roundtrip");

        wire::AdminArticleTrashPurgeIntent intent{9, 1, wire::ArticleTrashPurgeDisposition::HardDelete, crypto::make_uuid_v4()};
        auto inf = wire::Aeds::encode_record(intent);
        check(wire::Aeds::decode_record<wire::AdminArticleTrashPurgeIntent>(inf) == intent, "TrashPurgeIntent roundtrip");

        wire::AdminArticleTrashPurgeReceipt rcpt{9, 1, wire::ArticleTrashPurgeDisposition::HardDelete};
        auto rf = wire::Aeds::encode_record(rcpt);
        check(wire::Aeds::decode_record<wire::AdminArticleTrashPurgeReceipt>(rf) == rcpt, "TrashPurgeReceipt roundtrip");

        auto adm_auth = contracts::encode_auth_authenticated_admin_frame(7);
        auto adm_pay = wire::Aeds::decode(adm_auth, wire::FrameType::AuthLoginFlow);
        check(adm_pay.size() == wire::layouts::PasskeyAuthLoginFlowSize &&
              read_i32_le(adm_pay.data()) == 7 && adm_pay[4] == 1 && adm_pay[7] == 1,
              "Unified AuthLoginFlow admin frame preserves account_id");

        contracts::CommentAuthorWireView badge_author{3, "Alice", "zh-CN", "author", ""};
        contracts::CommentRootWireView rv{};
        rv.node.id = 101;
        rv.node.root_id = 101;
        rv.node.content = "Official note";
        rv.node.author = badge_author;
        std::array<contracts::CommentRootWireView, 1> roots = {rv};
        auto root_frame = contracts::encode_comment_roots_frame(roots, std::nullopt);
        auto root_pay = wire::Aeds::decode(root_frame, wire::FrameType::CommentTreeRootCursor);
        std::string_view root_sv(reinterpret_cast<const char*>(root_pay.data()), root_pay.size());
        check(root_sv.find("author") != std::string_view::npos, "CommentNodeWireView carries official author badge");
    }

    // Zero-copy pointer-span list & hot encoders match value-span encoders bit-for-bit
    std::vector<contracts::PublishedArticleRecord> recs(2);
    recs[0].id = 11; recs[0].title = "First"; recs[0].views = 50; recs[0].published_at_ms = 1730000000000LL;
    recs[1].id = 12; recs[1].title = "Second"; recs[1].views = 80; recs[1].published_at_ms = 1730000100000LL;
    std::array<const contracts::PublishedArticleRecord*, 2> ptrs = {&recs[0], &recs[1]};
    auto list_val = contracts::encode_article_list_frame(5, 2, recs, "cur-1");
    auto list_ptr = contracts::encode_article_list_frame_ptrs(5, 2, ptrs, "cur-1");
    check(list_val == list_ptr, "encode_article_list_frame_ptrs bit-exact parity");
    auto hot_val = contracts::encode_article_hot_frame(5, recs);
    auto hot_ptr = contracts::encode_article_hot_frame_ptrs(5, ptrs);
    check(hot_val == hot_ptr, "encode_article_hot_frame_ptrs bit-exact parity");

    // Flip 1 bit -> CRC16 Slice-by-8 must reject
    frame.back() ^= 0x01;
    bool caught = false;
    try {
        (void)wire::Aeds::decode_record<wire::Draft>(frame);
    } catch (const ProtocolError&) {
        caught = true;
    }
    check(caught, "CRC16 Slice-by-8 corruption detection");
    std::cout << "  [PASS] AEDS v2 In-Place Framing, Zero-Copy Ptr Encoders, Slice-by-8 CRC16 & Record Codec\n";
}

void test_p256_rfc6979_vectors() {
    // RFC 6979 appendix A.2.5: P-256/SHA-256. Preserve the canonical
    // low-S form used by the server (the "sample" vector supplies high-S).
    const auto raw = from_hex("c9afa9d845ba75166b5c215767b1d6934e50c3db36e89b127b8a622b120f6721").value();
    const auto public_key = from_hex(
        "0460fed4ba255a9d31c961eb74c6356d68c049b8923b61fa6ce669622e60f29fb6"
        "7903fe1008b8bc99a41ae9e95628bc64f2f1b20c2d7e9f5177a3c294d4462299").value();
    const auto pair = crypto::p256_load_pkcs8(raw);
    check(pair && std::ranges::equal(pair->uncompressed_public, public_key),
          "RFC 6979 P-256 canonical public key");
    const auto scalar = crypto::p256_load_private_scalar(pair->pkcs8_der);
    check(scalar && std::ranges::equal(*scalar, raw), "P-256 scalar-only parser preserves PKCS#8 identity");
    const std::array<std::uint8_t, 32> zero{};
    check(!crypto::p256_load_private_scalar(zero), "P-256 scalar-only parser rejects zero");
    const auto order = from_hex("ffffffff00000000ffffffffffffffffbce6faada7179e84f3b9cac2fc632551").value();
    check(!crypto::p256_load_private_scalar(order), "P-256 scalar-only parser rejects group order");
    const auto sample = from_hex(
        "efd48b2aacb6a8fd1140dd9cd45e81d69d2c877b56aaf991c34d0ea84eaf3716"
        "0834e36ad29a83bf2bc9385e491d6099c8fdf9d1ed67aa7ea5f51f93782857a9").value();
    const auto other = from_hex(
        "f1abb023518351cd71d881567b1ea663ed3efcf6c5132b354f28d3b0b7d38367"
        "019f4113742a2b14bd25926b49c649155f267e60d3814b4c0cc84250e46f0083").value();
    auto sign_sample = crypto::p256_sign_p1363(*scalar, as_bytes("sample"));
    const auto sign_other = crypto::p256_sign_p1363(*scalar, as_bytes("test"));
    check(std::ranges::equal(sign_sample, sample) && std::ranges::equal(sign_other, other),
          "RFC 6979 deterministic P-256 signatures including low-S normalization");
    check(crypto::p256_verify_p1363(pair->uncompressed_public, as_bytes("sample"), sign_sample),
          "RFC 6979 P-256 signature verification");
    sign_sample.back() ^= 1;
    check(!crypto::p256_verify_p1363(pair->uncompressed_public, as_bytes("sample"), sign_sample),
          "P-256 rejects modified signature");
    std::cout << "  [PASS] RFC 6979 deterministic P-256 key and signature vectors\n";
}

void test_low_level_primitives_and_crypto() {
    // Hardware SHA-256 (NIST short + multi-KB streaming)
    auto h = crypto::Sha256::hash("abc");
    check(to_lower_hex(h) == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad", "SHA-256 NIST vector");
    std::vector<std::uint8_t> big(8197);
    for (std::size_t i = 0; i < big.size(); ++i) big[i] = static_cast<std::uint8_t>((i * 73 + 19) & 0xFFu);
    crypto::Sha256 st_sha;
    st_sha.update(std::span<const std::uint8_t>(big.data(), 137));
    st_sha.update(std::span<const std::uint8_t>(big.data() + 137, 4096));
    st_sha.update(std::span<const std::uint8_t>(big.data() + 4233, big.size() - 4233));
    check(st_sha.finalize() == crypto::Sha256::hash(big), "SHA-256 hardware streaming parity");

    // Zero-alloc PBKDF2-HMAC-SHA256 RFC 6070 vector (c=4096)
    auto pbk = crypto::pbkdf2_hmac_sha256(as_bytes("password"), as_bytes("salt"), 4096);
    check(to_lower_hex(pbk) == "c5e478d59288c841aa530db6845c4c8d962893a001ce4e11a4963873aa98134a",
          "Zero-alloc PBKDF2-HMAC-SHA256 RFC 6070 vector");

    // Official NIST SP 800-38D AES-256-GCM Test Cases 13..16 + OpenSSL 3 cross-verified 137B/73B multi-block vector!
    auto check_gcm_vec = [&](std::string_view k_hex, std::string_view iv_hex, std::string_view pt_hex,
                             std::string_view aad_hex, std::string_view exp_ct_hex, std::string_view exp_tag_hex,
                             std::string_view label) {
        auto kv = from_hex(k_hex), ivv = from_hex(iv_hex), ptv = from_hex(pt_hex), aadv = from_hex(aad_hex);
        check(kv && kv->size() == 32 && ivv && ivv->size() == 12 && ptv && aadv, label);
        std::array<std::uint8_t, 32> k{};
        std::array<std::uint8_t, 12> iv{};
        std::memcpy(k.data(), kv->data(), 32);
        std::memcpy(iv.data(), ivv->data(), 12);
        std::array<std::uint8_t, 16> out_tag{};
        auto ct = crypto::aes256_gcm_seal(k, iv, *ptv, *aadv, out_tag);
        check(to_lower_hex(ct) == exp_ct_hex, label);
        check(to_lower_hex(out_tag) == exp_tag_hex, label);
        auto pt_dec = crypto::aes256_gcm_open(k, iv, ct, *aadv, out_tag);
        check(pt_dec.has_value() && crypto::fixed_time_equals(*pt_dec, *ptv), label);
    };
    check_gcm_vec(
        "0000000000000000000000000000000000000000000000000000000000000000", "000000000000000000000000", "", "",
        "", "530f8afbc74536b9a963b4f1c4cb738b", "NIST SP 800-38D AES-256-GCM TC13 (empty)");
    check_gcm_vec(
        "0000000000000000000000000000000000000000000000000000000000000000", "000000000000000000000000",
        "00000000000000000000000000000000", "",
        "cea7403d4d606b6e074ec5d3baf39d18", "d0d1c8a799996bf0265b98b5d48ab919", "NIST SP 800-38D AES-256-GCM TC14 (16B)");
    check_gcm_vec(
        "feffe9928665731c6d6a8f9467308308feffe9928665731c6d6a8f9467308308", "cafebabefacedbaddecaf888",
        "d9313225f88406e5a55909c5aff5269a86a7a9531534f7da2e4c303d8a318a721c3c0c95956809532fcf0e2449a6b525b16aedf5aa0de657ba637b391aafd255", "",
        "522dc1f099567d07f47f37a32a84427d643a8cdcbfe5c0c97598a2bd2555d1aa8cb08e48590dbb3da7b08b1056828838c5f61e6393ba7a0abcc9f662898015ad",
        "b094dac5d93471bdec1a502270e3cc6c", "NIST SP 800-38D AES-256-GCM TC15 (64B 4-way stitched)");
    check_gcm_vec(
        "feffe9928665731c6d6a8f9467308308feffe9928665731c6d6a8f9467308308", "cafebabefacedbaddecaf888",
        "d9313225f88406e5a55909c5aff5269a86a7a9531534f7da2e4c303d8a318a721c3c0c95956809532fcf0e2449a6b525b16aedf5aa0de657ba637b39",
        "feedfacedeadbeeffeedfacedeadbeefabaddad2",
        "522dc1f099567d07f47f37a32a84427d643a8cdcbfe5c0c97598a2bd2555d1aa8cb08e48590dbb3da7b08b1056828838c5f61e6393ba7a0abcc9f662",
        "76fc6ece0f4e1768cddf8853bb2d551b", "NIST SP 800-38D AES-256-GCM TC16 (60B PT + 20B AAD)");
    {
        std::vector<std::uint8_t> pt137(137), aad73(73);
        for (std::size_t i = 0; i < pt137.size(); ++i) pt137[i] = static_cast<std::uint8_t>((i * 73 + 19) & 0xFFu);
        for (std::size_t i = 0; i < aad73.size(); ++i) aad73[i] = static_cast<std::uint8_t>((i * 37 + 5) & 0xFFu);
        check_gcm_vec(
            "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef", "112233445566778899aabbcc",
            to_lower_hex(pt137), to_lower_hex(aad73),
            "ee1cf47637b97c8d57fcd60ef9de483558c30d0453b8fa53b2734e302f180798c1442ac26a4be522b97364330e215a0d89980fcb2350d06c57b93db9dacf1f31f08966295d983b2f9d33c9fecb7d20ce2127fd4bd219bbf743324da27ae4a3f1e1a89f8bc3ca0c72d74ecc63960f72cc9a9bde9eb05363aa083bd07379439431bc91d285ed06eaf996",
            "cb6a3f7eb780cef082cad0d424b26cb7", "OpenSSL 3 AES-256-GCM 137B PT + 73B AAD (2x4-way + tail)");
    }

    // Hardware AES-256-GCM + 4-way stitched CTR/GHASH across all block/unaligned/AAD boundaries
    std::array<std::uint8_t, 32> key{};
    crypto::fill_random(key);
    std::array<std::uint8_t, 4> aad = {1, 2, 3, 4};
    auto sealed = crypto::seal_envelope(key, big, aad);
    check(sealed.size() == 12 + big.size() + 16, "AES-256-GCM 8KB envelope length");
    auto opened = crypto::open_envelope(key, sealed, aad);
    check(opened.has_value() && crypto::fixed_time_equals(*opened, big), "AES-256-GCM + PMULL 8KB open");
    sealed[4000] ^= 0x80;
    check(!crypto::open_envelope(key, sealed, aad).has_value(), "AES-256-GCM tamper rejection");

    // Exhaustive AES-256-GCM length & AAD boundary matrix (0..257 B, hitting 0, 16B, 64B, partial tails)
    constexpr std::array<std::size_t, 12> kGcmLens = {0, 1, 15, 16, 17, 63, 64, 65, 127, 128, 129, 257};
    constexpr std::array<std::size_t, 5> kAadLens = {0, 1, 16, 64, 65};
    for (std::size_t plen : kGcmLens) {
        for (std::size_t alen : kAadLens) {
            auto pt_sub = std::span<const std::uint8_t>(big.data(), plen);
            auto aad_sub = std::span<const std::uint8_t>(big.data() + 512, alen);
            auto env = crypto::seal_envelope(key, pt_sub, aad_sub);
            auto dec = crypto::open_envelope(key, env, aad_sub);
            check(dec.has_value() && crypto::fixed_time_equals(*dec, pt_sub), "AES-256-GCM boundary roundtrip");
            env.back() ^= 0x01; // flip 1 tag bit
            check(!crypto::open_envelope(key, env, aad_sub).has_value(), "AES-256-GCM tag tamper rejection");
        }
    }

    // Hardware CRC-32 (RFC 1952 "123456789" -> 0xCBF43926 + bitwise reference parity across 4-way stripe boundaries!)
    check(zip::crc32(as_bytes("123456789")) == 0xCBF43926u, "Hardware CRC-32 standard check value");
    auto ref_crc32 = [](std::span<const std::uint8_t> d, std::uint32_t seed) noexcept -> std::uint32_t {
        std::uint32_t c = ~seed;
        for (std::uint8_t b : d) {
            c ^= b;
            for (int bit = 0; bit < 8; ++bit) c = (c >> 1) ^ ((c & 1u) ? 0xEDB88320u : 0u);
        }
        return ~c;
    };
    auto ref_adler32 = [](std::span<const std::uint8_t> d) noexcept -> std::uint32_t {
        std::uint32_t s1 = 1, s2 = 0;
        for (std::uint8_t b : d) {
            s1 = (s1 + b) % 65521u;
            s2 = (s2 + s1) % 65521u;
        }
        return (s2 << 16) | s1;
    };
    constexpr std::array<std::size_t, 16> kCrcLens = {
        0, 1, 7, 8, 15, 16, 63, 64, 65, 511, 512, 513, 4095, 4096, 4097, 8197
    };
    for (std::size_t clen : kCrcLens) {
        auto sub = std::span<const std::uint8_t>(big.data(), clen);
        check(zip::crc32(sub, 0u) == ref_crc32(sub, 0u), "Parallel CRC-32 exact bitwise parity (seed=0)");
        check(zip::crc32(sub, 0x13579BDFu) == ref_crc32(sub, 0x13579BDFu), "Parallel CRC-32 exact bitwise parity (seed!=0)");
        check(zip::adler32(sub) == ref_adler32(sub), "SIMD Adler-32 exact scalar parity");
    }
    for (std::size_t offset = 0; offset < 16; ++offset) {
        auto tail = std::span<const std::uint8_t>(big).subspan(offset);
        for (std::size_t len = 0; len <= 520; ++len) {
            const auto bytes = tail.first(len);
            check(zip::crc32(bytes, 0x13579BDFu) == ref_crc32(bytes, 0x13579BDFu),
                  "CRC32 exact parity across short stripes, seeds and pointer alignments");
        }
        for (const std::size_t len : {4093, 4096, 4099, 4351, 4352, 4607, 4608, 8179}) {
            const auto bytes = tail.first(len);
            check(zip::crc32(bytes, 0) == ref_crc32(bytes, 0), "CRC32 large stripe with residual parity");
        }
    }
    std::vector<std::uint8_t> adler_max(65536 + 16, 0xffu);
    for (std::size_t offset = 0; offset < 16; ++offset) {
        const auto random_bytes = std::span<const std::uint8_t>(big).subspan(offset);
        const auto max_bytes = std::span<const std::uint8_t>(adler_max).subspan(offset);
        for (const std::size_t size : {63, 64, 65, 127, 128, 129, 4079, 4080, 4081, 5551, 5552, 5553, 8179}) {
            check(zip::adler32(random_bytes.first(size)) == ref_adler32(random_bytes.first(size)) &&
                  zip::adler32(max_bytes.first(size)) == ref_adler32(max_bytes.first(size)),
                  "Adler32 vector batches preserve unaligned tails and worst-case sums");
        }
        check(zip::adler32(max_bytes.first(65536)) == ref_adler32(max_bytes.first(65536)),
              "Adler32 long all-255 input stays exact across many vector batches");
    }
    std::uint32_t c_full = zip::crc32(big);
    std::uint32_t c_part = zip::crc32(std::span<const std::uint8_t>(big.data(), 1003));
    c_part = zip::crc32(std::span<const std::uint8_t>(big.data() + 1003, big.size() - 1003), c_part);
    check(c_full == c_part, "Hardware CRC-32 incremental seed parity");

    // Branchless LUT Hex & Base64/Base64Url exhaustive edge lengths (0..67)
    for (std::size_t blen = 0; blen <= 67; ++blen) {
        auto sub = std::span<const std::uint8_t>(big.data() + 17, blen);
        auto hx = to_lower_hex(sub);
        check(is_lower_hex(hx, blen * 2), "LUT is_lower_hex valid");
        auto hdec = from_hex(hx, true);
        check(hdec.has_value() && crypto::fixed_time_equals(*hdec, sub), "LUT hex roundtrip");
        auto b64 = base64_encode(sub, false, true);
        auto b64d = base64_decode(b64, false, true);
        check(b64d.has_value() && crypto::fixed_time_equals(*b64d, sub), "LUT base64 std roundtrip");
        auto b64u = base64url_encode(sub);
        check(is_base64url_chars(b64u), "LUT is_base64url_chars valid");
        auto b64ud = base64url_decode(b64u);
        check(b64ud.has_value() && crypto::fixed_time_equals(*b64ud, sub), "LUT base64url roundtrip");
    }
    check(!from_hex("zz", false).has_value() && !from_hex("AB", true).has_value(), "LUT from_hex rejects invalid");
    check(!base64_decode("@@@@").has_value() && !base64url_decode("abc+").has_value(), "LUT base64_decode rejects invalid");

    // ECDSA P-256 + Ed25519 + TOTP
    auto kp = crypto::p256_generate_keypair();
    auto reloaded = crypto::p256_load_pkcs8(kp.pkcs8_der);
    check(reloaded.has_value() && reloaded->uncompressed_public == kp.uncompressed_public, "P-256 PKCS#8 roundtrip");
    auto spki_pub = crypto::p256_parse_spki_public(kp.spki_der);
    check(spki_pub.has_value() && *spki_pub == kp.uncompressed_public, "P-256 SPKI parse");
    auto sig_p1363 = crypto::p256_sign_p1363(kp.private_scalar, as_bytes("FsusBlogV3"));
    check(crypto::p256_verify_p1363(kp.uncompressed_public, as_bytes("FsusBlogV3"), sig_p1363), "P-256 P1363 verify");
    auto sig_der = crypto::p256_sign_der(kp.private_scalar, as_bytes("FsusBlogV3"));
    check(crypto::p256_verify_der(kp.uncompressed_public, as_bytes("FsusBlogV3"), sig_der), "P-256 DER verify");

    std::array<std::uint8_t, 32> ed_seed{};
    crypto::fill_random(ed_seed);
    auto ed_pub = crypto::ed25519_public_from_seed(ed_seed);
    auto ed_sig = crypto::ed25519_sign(ed_seed, as_bytes("FsusBlogV3"));
    check(crypto::ed25519_verify(ed_pub, as_bytes("FsusBlogV3"), ed_sig), "Ed25519 sign/verify");

    auto totp_seed = crypto::random_bytes(20);
    auto code_num = crypto::totp_compute(totp_seed, 1700000000);
    check(crypto::totp_verify(totp_seed, std::format("{:06}", code_num), 1700000010, 1), "TOTP verify");

    // SWAR UTF-8 fast-path (pure ASCII + mixed CJK + 4-byte emoji + invalid)
    std::string ascii_long(257, 'A');
    check(is_valid_utf8(ascii_long) && utf16_length(ascii_long) == 257 && utf8_codepoints(ascii_long) == 257,
          "SWAR UTF-8 pure ASCII");
    std::string mixed = "HelloWorld123456 繁简检索 \xF0\x9F\x9A\x80 End!";
    check(is_valid_utf8(mixed), "SWAR UTF-8 mixed valid");
    check(utf8_codepoints(mixed) == 17 + 4 + 1 + 1 + 5, "SWAR utf8_codepoints mixed");
    check(utf16_length(mixed) == 17 + 4 + 1 + 2 + 5, "SWAR utf16_length surrogate pair");
    std::string bad_utf8 = "abcdefg\xFFhijkl";
    check(!is_valid_utf8(bad_utf8), "SWAR UTF-8 invalid byte rejection");

    // StripedCounter concurrent stress (8 threads x 50,000 increments)
    StripedCounter sc;
    {
        std::vector<std::jthread> threads;
        for (int t = 0; t < 8; ++t) {
            threads.emplace_back([&sc]() {
                for (int i = 0; i < 50000; ++i) sc.add(1);
            });
        }
    }
    check(sc.sum() == 400000ULL, "StripedCounter 8-thread exact sum");

    // IpCidrTable merged-interval O(log N) lookup
    IpCidrTable cidr;
    check(cidr.add_cidr_v4("10.0.0.0/8"), "CIDR 10/8");
    check(cidr.add_cidr_v4("10.12.0.0/16"), "CIDR nested 10.12/16");
    check(cidr.add_cidr_v4("192.168.1.0/24"), "CIDR 192.168.1/24");
    check(cidr.add_cidr_v4("192.168.2.0/24"), "CIDR adjacent 192.168.2/24");
    cidr.finalize();
    check(cidr.interval_count() == 2, "IpCidrTable merges nested & adjacent intervals");
    check(cidr.contains_ip("10.255.255.254") && cidr.contains_ip("192.168.1.42") && cidr.contains_ip("192.168.2.99"),
          "IpCidrTable positive matches");
    check(!cidr.contains_ip("11.0.0.1") && !cidr.contains_ip("192.168.3.1"), "IpCidrTable negative matches");

    // FlatAcAutomaton single-pass DFA scan
    FlatAcAutomaton ac;
    std::array<std::string_view, 3> pats = {"script", "onerror", "javascript:"};
    ac.build(pats, true);
    check(ac.contains_any("<img ONERROR=alert(1)>"), "FlatAcAutomaton case-insensitive hit");
    check(!ac.contains_any("clean markdown content"), "FlatAcAutomaton clean text");
    std::size_t hits = 0;
    std::uint32_t seen_mask = 0;
    ac.scan("Try JavaScript: with <SCRIPT> and onError", [&](const FlatAcAutomaton::Match& m) {
        ++hits;
        seen_mask |= (1u << m.pattern_id);
        return true;
    });
    // "JavaScript:" matches both suffix "script" (via dict_link) and "javascript:", plus "<SCRIPT>" and "onError" = 4 hits, all 3 pattern IDs
    check(hits == 4 && seen_mask == 0b111u, "FlatAcAutomaton scan finds all 4 overlapping matches across all 3 patterns");

    // OS memory budget + unlinked temp file + mmap
    check(sys::available_memory_bytes() >= 64ULL * 1024 * 1024, "available_memory_bytes valid");
    auto tmpf = sys::FileFd::create_unlinked_temp();
    tmpf.write_all(as_bytes("FsusBlogV3-Mmap-Spool"));
    auto mv = sys::MmapView::map_readonly(tmpf);
    check(mv.valid() && crypto::fixed_time_equals(mv.bytes(), as_bytes("FsusBlogV3-Mmap-Spool")),
          "Unlinked temp file + MmapView roundtrip");

    std::cout << "  [PASS] Hardware Crypto (SHA-256/AES-GCM/PMULL/CRC32), SWAR UTF-8, StripedCounter, IpCidrTable, FlatAcAutomaton\n";
}

void test_quic_tls_crypto_and_udp_primitives() {
    auto hex_arr32 = [](std::string_view hex) {
        auto v = from_hex(hex).value();
        check(v.size() == 32, "Expected 32-byte hex vector");
        std::array<std::uint8_t, 32> out{};
        std::memcpy(out.data(), v.data(), 32);
        return out;
    };
    auto hex_arr16 = [](std::string_view hex) {
        auto v = from_hex(hex).value();
        check(v.size() == 16, "Expected 16-byte hex vector");
        std::array<std::uint8_t, 16> out{};
        std::memcpy(out.data(), v.data(), 16);
        return out;
    };
    auto hex_arr12 = [](std::string_view hex) {
        auto v = from_hex(hex).value();
        check(v.size() == 12, "Expected 12-byte hex vector");
        std::array<std::uint8_t, 12> out{};
        std::memcpy(out.data(), v.data(), 12);
        return out;
    };

    // 1. FIPS 180-4 SHA-384 + HMAC-SHA384 + HKDF-SHA384
    {
        auto d384 = crypto::Sha384::hash(as_bytes("abc"));
        check(to_lower_hex(d384) ==
              "cb00753f45a35e8bb5a03d699ac65007272c32ab0eded1631a8b605a43ff5bed8086072ba1e7cc2358baeca134c825a7",
              "SHA-384('abc') matches FIPS 180-4 vector");
        auto prk384 = crypto::hkdf_extract_sha384(as_bytes("salt"), as_bytes("ikm"));
        std::array<std::uint8_t, 32> key384{};
        crypto::hkdf_expand_label_sha384(prk384, "quic key", {}, key384);
        check(key384 != std::array<std::uint8_t, 32>{}, "HKDF-SHA384 Expand-Label produces non-zero key");
    }

    // 2. RFC 7748 §6.1 X25519 Official Diffie-Hellman Test Vector + low-order rejection
    {
        const auto a_priv = hex_arr32("77076d0a7318a57d3c16c17251b26645df4c2f87ebc0992ab177fba51db92c2a");
        const auto a_pub = crypto::x25519_public_from_private(a_priv);
        check(to_lower_hex(a_pub) == "8520f0098930a754748b7ddcb43ef75a0dbf3a0d26381af4eba4a98eaa9b4e6a",
              "RFC 7748 X25519 Alice public key exact match");

        const auto b_priv = hex_arr32("5dab087e624a8a4b79e17f8b83800ee66f3bb1292618b6fd1c2f8b27ff88e0eb");
        const auto b_pub = crypto::x25519_public_from_private(b_priv);
        check(to_lower_hex(b_pub) == "de9edb7d7b7dc1b4d35b61c2ece435373f8343c85b78674dadfc7e146f882b4f",
              "RFC 7748 X25519 Bob public key exact match");

        const auto shared_ab = crypto::x25519_shared_secret(a_priv, b_pub);
        const auto shared_ba = crypto::x25519_shared_secret(b_priv, a_pub);
        check(shared_ab.has_value() && shared_ba.has_value() && *shared_ab == *shared_ba &&
              to_lower_hex(*shared_ab) == "4a5d9d5ba4ce2de1728e3bf480350f25e07e21c947d19e3376f09b3c1e161742",
              "RFC 7748 X25519 shared secret exact match");

        // Low-order peer point (all zeros) must be rejected per RFC 7748 §6.1
        constexpr std::array<std::uint8_t, 32> zero_pub{};
        check(!crypto::x25519_shared_secret(a_priv, zero_pub).has_value(),
              "X25519 rejects all-zero low-order peer public key");
    }

    // 3. P-256 ECDHE agreement + off-curve rejection
    {
        auto kp1 = crypto::p256_generate_keypair();
        auto kp2 = crypto::p256_generate_keypair();
        auto s12 = crypto::p256_ecdhe_shared_secret(kp1.private_scalar, kp2.uncompressed_public);
        auto s21 = crypto::p256_ecdhe_shared_secret(kp2.private_scalar, kp1.uncompressed_public);
        check(s12.has_value() && s21.has_value() && *s12 == *s21, "P-256 ECDHE shared secrets agree");
        auto bad_pub = kp2.uncompressed_public;
        bad_pub[64] ^= 0x01u;
        check(!crypto::p256_ecdhe_shared_secret(kp1.private_scalar, bad_pub).has_value(),
              "P-256 ECDHE rejects off-curve peer public key");
    }

    // 4. NIST SP 800-38D AES-128-GCM official Test Case 4 (60B PT + 20B AAD) & in-place AesGcmContext
    {
        const auto k = hex_arr16("feffe9928665731c6d6a8f9467308308");
        const auto iv = hex_arr12("cafebabefacedbaddecaf888");
        const auto pt = from_hex(
            "d9313225f88406e5a55909c5aff5269a86a7a9531534f7da2e4c303d8a318a72"
            "1c3c0c95956809532fcf0e2449a6b525b16aedf5aa0de657ba637b39").value();
        const auto aad = from_hex("feedfacedeadbeeffeedfacedeadbeefabaddad2").value();
        std::array<std::uint8_t, 16> tag{};
        auto ct = crypto::aes128_gcm_seal(k, iv, pt, aad, tag);
        check(to_lower_hex(ct) ==
              "42831ec2217774244b7221b784d0d49ce3aa212f2c02a4e035c17e2329aca12e"
              "21d514b25466931c7d8f6a5aac84aa051ba30b396a0aac973d58e091" &&
              to_lower_hex(tag) == "5bc94fbc3221a5db94fae95ae7121a47",
              "AES-128-GCM matches NIST SP 800-38D Test Case 4 bit-exact");

        // In-place AesGcmContext seal + open + tamper check (AES-128 & AES-256)
        crypto::AesGcmContext ctx128;
        ctx128.init_aes128(k);
        std::vector<std::uint8_t> buf = pt;
        std::array<std::uint8_t, 16> tag2{};
        ctx128.seal(iv, aad, buf, buf.data(), tag2);
        check(buf == ct && tag2 == tag, "In-place AesGcmContext AES-128 seal matches NIST vector");
        std::array<std::uint8_t, 16> bad_tag = tag2;
        bad_tag[0] ^= 0x80u;
        check(!ctx128.open(iv, aad, buf, bad_tag, buf.data()) && buf == ct,
              "In-place AesGcmContext open rejects tampered tag without modifying ciphertext");
        check(ctx128.open(iv, aad, buf, tag2, buf.data()) && buf == pt,
              "In-place AesGcmContext open decrypts bit-exact");

        // Multi-block (>64B stitched 4-way loop) AES-128-GCM round-trip
        std::vector<std::uint8_t> big(1234, 0xA5u);
        for (std::size_t i = 0; i < big.size(); ++i) big[i] = static_cast<std::uint8_t>(i * 31 + 7);
        std::vector<std::uint8_t> big_buf = big;
        ctx128.seal(iv, aad, big_buf, big_buf.data(), tag2);
        check(big_buf != big && ctx128.open(iv, aad, big_buf, tag2, big_buf.data()) && big_buf == big,
              "4-way stitched AES-128-GCM handles 1234-byte QUIC payload in place");
    }

    // 5. RFC 9001 Appendix A.1 QUIC v1 Initial Secrets + Header Protection Keys Exact Vectors
    {
        const auto dcid = from_hex("8394c8f03e515708").value();
        const auto salt = from_hex("38762cf7f55934b34d179ae6a4c80cadccbb7f0a").value();
        const auto initial_secret = crypto::hkdf_extract_sha256(salt, dcid);
        check(to_lower_hex(initial_secret) == "7db5df06e7a69e432496adedb00851923595221596ae2ae9fb8115c1e9ed0a44",
              "RFC 9001 A.1 initial_secret exact match");

        std::array<std::uint8_t, 32> client_sec{}, server_sec{};
        crypto::hkdf_expand_label_sha256(initial_secret, "client in", {}, client_sec);
        crypto::hkdf_expand_label_sha256(initial_secret, "server in", {}, server_sec);
        check(to_lower_hex(client_sec) == "c00cf151ca5be075ed0ebfb5c80323c42d6b7db67881289af4008f1f6c357aea" &&
              to_lower_hex(server_sec) == "3c199828fd139efd216c155ad844cc81fb82fa8d7446fa7d78be803acdda951b",
              "RFC 9001 A.1 client/server initial secrets exact match");

        std::array<std::uint8_t, 16> c_key{}, c_hp{}, s_key{}, s_hp{};
        std::array<std::uint8_t, 12> c_iv{}, s_iv{};
        crypto::hkdf_expand_label_sha256(client_sec, "quic key", {}, c_key);
        crypto::hkdf_expand_label_sha256(client_sec, "quic iv", {}, c_iv);
        crypto::hkdf_expand_label_sha256(client_sec, "quic hp", {}, c_hp);
        crypto::hkdf_expand_label_sha256(server_sec, "quic key", {}, s_key);
        crypto::hkdf_expand_label_sha256(server_sec, "quic iv", {}, s_iv);
        crypto::hkdf_expand_label_sha256(server_sec, "quic hp", {}, s_hp);
        check(to_lower_hex(c_key) == "1f369613dd76d5467730efcbe3b1a22d" &&
              to_lower_hex(c_iv)  == "fa044b2f42a3fd3b46fb255c" &&
              to_lower_hex(c_hp)  == "9f50449e04a0e810283a1e9933adedd2" &&
              to_lower_hex(s_key) == "cf3a5331653c364c88f0f379b6067e37" &&
              to_lower_hex(s_iv)  == "0ac1493ca1905853b0bba03e" &&
              to_lower_hex(s_hp)  == "c206b8d9b9f0f37644430b490eeaa314",
              "RFC 9001 A.1 client/server quic key, iv, hp exact match");

        // RFC 9001 Appendix A.2 header protection mask check on sample
        const auto sample = hex_arr16("d1b1c98dd7689fb8ec11d242b123dc9b");
        const auto mask = crypto::aes128_ecb_block(c_hp, sample);
        check(to_lower_hex(std::span<const std::uint8_t>(mask.data(), 5)) == "437b9aec36",
              "RFC 9001 A.2 AES-128-ECB header protection mask exact match");
    }

    // 6. Self-signed X.509 v3 P-256 cert + PEM round-trip + Ed25519 PKCS#8 loader
    {
        auto id = crypto::generate_self_signed_p256_identity("localhost");
        check(id.key_type == crypto::TlsKeyType::P256 && id.cert_chain_der.size() == 1 && id.cert_chain_der[0][0] == 0x30,
              "Generated self-signed X.509 v3 P-256 identity");
        const std::string cert_pem = crypto::encode_der_cert_to_pem(id.cert_chain_der[0]);
        auto kp = crypto::p256_load_pkcs8(id.private_key);
        check(kp.has_value(), "Reload P-256 PKCS#8");
        auto reloaded = crypto::load_tls_identity_pem(cert_pem, kp->pkcs8_der);
        check(reloaded.has_value() && reloaded->key_type == crypto::TlsKeyType::P256 &&
              reloaded->private_key == id.private_key && reloaded->cert_chain_der == id.cert_chain_der,
              "TLS identity PEM/PKCS#8 round-trip matches bit-exact");

        // Ed25519 PKCS#8 DER parse check (RFC 8410)
        std::vector<std::uint8_t> ed_pkcs8{
            0x30, 0x2E, 0x02, 0x01, 0x00, 0x30, 0x05, 0x06, 0x03, 0x2B, 0x65, 0x70,
            0x04, 0x22, 0x04, 0x20,
        };
        std::array<std::uint8_t, 32> ed_seed{};
        for (std::size_t i = 0; i < 32; ++i) { ed_seed[i] = static_cast<std::uint8_t>(i + 1); ed_pkcs8.push_back(ed_seed[i]); }
        crypto::TlsKeyType kt = crypto::TlsKeyType::P256;
        auto parsed_ed = crypto::load_tls_private_key(ed_pkcs8, kt);
        check(parsed_ed.has_value() && kt == crypto::TlsKeyType::Ed25519 && *parsed_ed == ed_seed,
              "Ed25519 PKCS#8 private key loader extracts exact 32-byte seed");
    }

    // 7. Non-blocking UDP loopback send/recv + batch recv
    {
        int srv_fd = sys::create_nonblocking_udp_listener("127.0.0.1", 0, false);
        int cli_fd = sys::create_nonblocking_udp_client(false);
        const std::uint16_t port = sys::socket_local_port(srv_fd);
        check(port != 0, "UDP listener bound ephemeral loopback port");
        auto dst = sys::udp_endpoint_from_ip("127.0.0.1", port);
        check(dst.has_value() && dst->is_loopback && dst->to_ip_string() == "127.0.0.1", "Parsed IPv4 loopback UdpEndpoint");

        bool wb = false;
        std::array<std::uint8_t, 64> rx{};
        sys::UdpEndpoint peer{};
        check(sys::udp_recvfrom_nonblocking(srv_fd, rx, peer, wb) == 0 && wb, "Empty UDP recv returns would_block");

        const auto msg1 = as_bytes("fsus-quic-udp-1");
        const auto msg2 = as_bytes("fsus-quic-udp-22");
        check(sys::udp_sendto_nonblocking(cli_fd, msg1, *dst, wb) == static_cast<std::ptrdiff_t>(msg1.size()) && !wb,
              "UDP client sends datagram 1");
        check(sys::udp_sendto_nonblocking(cli_fd, msg2, *dst, wb) == static_cast<std::ptrdiff_t>(msg2.size()) && !wb,
              "UDP client sends datagram 2");

        std::array<std::array<std::uint8_t, 64>, 4> batch_bufs{};
        std::array<std::uint8_t*, 4> ptrs{batch_bufs[0].data(), batch_bufs[1].data(), batch_bufs[2].data(), batch_bufs[3].data()};
        std::array<sys::UdpPacketMeta, 4> meta{};
        std::size_t got = 0;
        for (int retry = 0; retry < 20 && got < 2; ++retry) {
            std::size_t n = sys::udp_recv_batch(srv_fd, std::span(ptrs).subspan(got), 64, std::span(meta).subspan(got), wb);
            got += n;
            if (got < 2) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        check(got == 2 && meta[0].size == msg1.size() && meta[1].size == msg2.size() &&
              std::ranges::equal(std::span(batch_bufs[0].data(), meta[0].size), msg1) &&
              std::ranges::equal(std::span(batch_bufs[1].data(), meta[1].size), msg2) &&
              meta[0].peer.is_loopback && meta[0].peer.port != 0,
              "UDP batch recv receives both datagrams bit-exact with loopback peer address");

        sys::close_fd(cli_fd);
        sys::close_fd(srv_fd);
    }

    std::cout << "  [PASS] QUIC/TLS 1.3 Crypto & UDP Primitives (SHA-384, RFC 7748 X25519, P-256 ECDHE, NIST AES-128-GCM, RFC 9001 A.1/A.2, X.509 v3, Nonblocking UDP)\n";
}

void test_quic_wire_and_packet_crypto() {
    using namespace quic;

    // 1. RFC 9000 §A.1 VarInt exact vectors
    {
        const std::pair<std::uint64_t, std::string_view> vectors[] = {
            {37ULL, "25"},
            {15293ULL, "7bbd"},
            {494878333ULL, "9d7f3e7d"},
            {151288809941952652ULL, "c2197c5eff14e88c"},
        };
        for (const auto& [val, hex] : vectors) {
            std::vector<std::uint8_t> enc;
            append_varint(enc, val);
            check(to_lower_hex(enc) == hex, "QUIC varint encoding matches RFC 9000 A.1");
            std::size_t pos = 0;
            std::uint64_t dec = 0;
            check(read_varint(enc, pos, dec) && pos == enc.size() && dec == val, "QUIC varint decoding matches RFC 9000 A.1");
        }
        // RFC 9000 §16: non-minimal 2-byte encoding of 37 (`40 25`) must still decode to 37 cleanly
        const auto non_min = from_hex("4025").value();
        std::size_t pos = 0;
        std::uint64_t val = 0;
        check(read_varint(non_min, pos, val) && pos == 2 && val == 37, "QUIC varint accepts non-minimal encodings");
    }

    // 2. RFC 9000 Appendix A.3 Packet Number Reconstruction exact vector
    {
        check(decode_packet_number(0xa82f30eaULL, 0x9b32u, 16) == 0xa82f9b32ULL,
              "RFC 9000 A.3 packet number reconstruction exact match");
        check(packet_number_length(0, std::nullopt) == 1 &&
              packet_number_length(200, 0ULL) == 2 &&
              packet_number_length(40000, 0ULL) == 3,
              "RFC 9000 A.2 packet number encoding lengths");
    }

    // 3. QUIC Frame Codec (all frame types round-trip + multi-range ACK + malformed rejection)
    {
        std::array<std::uint8_t, 512> buf{};
        std::size_t len = 0;
        len += write_ping_frame(std::span(buf).subspan(len));
        const std::array<AckRange, 3> ranges{{{100, 105}, {90, 95}, {10, 12}}};
        len += write_ack_frame(std::span(buf).subspan(len), ranges, 42);
        len += write_crypto_frame(std::span(buf).subspan(len), 16, as_bytes("client-hello-frag"));
        len += write_stream_frame(std::span(buf).subspan(len), 4, 128, as_bytes("http3-body"), true, true);
        len += write_max_data_frame(std::span(buf).subspan(len), 4 * 1024 * 1024);
        len += write_max_stream_data_frame(std::span(buf).subspan(len), 4, 512 * 1024);
        len += write_max_streams_frame(std::span(buf).subspan(len), true, 64);
        len += write_reset_stream_frame(std::span(buf).subspan(len), 8, 0x010C, 2048);
        len += write_stop_sending_frame(std::span(buf).subspan(len), 12, 0x010C);
        constexpr std::array<std::uint8_t, 8> pchal{1, 2, 3, 4, 5, 6, 7, 8};
        len += write_path_challenge_frame(std::span(buf).subspan(len), pchal);
        len += write_path_response_frame(std::span(buf).subspan(len), pchal);
        constexpr std::array<std::uint8_t, 16> rtok{0xAA};
        const auto ncid = ConnectionId::from_span(as_bytes("cid12345")).value();
        len += write_new_connection_id_frame(std::span(buf).subspan(len), 2, 1, ncid, rtok);
        len += write_handshake_done_frame(std::span(buf).subspan(len));
        len += write_connection_close_frame(std::span(buf).subspan(len), false, transport_error::ProtocolViolation, 0x06, "bad");
        // Trailing padding
        buf[len++] = 0; buf[len++] = 0; buf[len++] = 0;

        std::size_t pos = 0;
        ParsedFrame f{};
        check(parse_frame(std::span(buf).first(len), pos, f) && f.kind == FrameKind::Ping, "Parse PING");
        check(parse_frame(std::span(buf).first(len), pos, f) && f.kind == FrameKind::Ack &&
              f.largest_acked == 105 && f.ack_delay == 42 && f.ack_range_count == 3 &&
              f.ack_ranges[0].smallest == 100 && f.ack_ranges[1].largest == 95 && f.ack_ranges[1].smallest == 90 &&
              f.ack_ranges[2].largest == 12 && f.ack_ranges[2].smallest == 10, "Parse multi-range ACK");
        check(parse_frame(std::span(buf).first(len), pos, f) && f.kind == FrameKind::Crypto &&
              f.offset == 16 && std::ranges::equal(f.data, as_bytes("client-hello-frag")), "Parse CRYPTO");
        check(parse_frame(std::span(buf).first(len), pos, f) && f.kind == FrameKind::Stream &&
              f.stream_id == 4 && f.offset == 128 && f.fin && std::ranges::equal(f.data, as_bytes("http3-body")), "Parse STREAM");
        check(parse_frame(std::span(buf).first(len), pos, f) && f.kind == FrameKind::MaxData && f.value == 4 * 1024 * 1024, "Parse MAX_DATA");
        check(parse_frame(std::span(buf).first(len), pos, f) && f.kind == FrameKind::MaxStreamData && f.stream_id == 4 && f.value == 512 * 1024, "Parse MAX_STREAM_DATA");
        check(parse_frame(std::span(buf).first(len), pos, f) && f.kind == FrameKind::MaxStreamsBidi && f.value == 64, "Parse MAX_STREAMS");
        check(parse_frame(std::span(buf).first(len), pos, f) && f.kind == FrameKind::ResetStream && f.stream_id == 8 && f.value == 0x010C && f.value2 == 2048, "Parse RESET_STREAM");
        check(parse_frame(std::span(buf).first(len), pos, f) && f.kind == FrameKind::StopSending && f.stream_id == 12 && f.value == 0x010C, "Parse STOP_SENDING");
        check(parse_frame(std::span(buf).first(len), pos, f) && f.kind == FrameKind::PathChallenge && f.path_data == pchal, "Parse PATH_CHALLENGE");
        check(parse_frame(std::span(buf).first(len), pos, f) && f.kind == FrameKind::PathResponse && f.path_data == pchal, "Parse PATH_RESPONSE");
        check(parse_frame(std::span(buf).first(len), pos, f) && f.kind == FrameKind::NewConnectionId && f.value == 2 && f.value2 == 1 && f.new_cid == ncid && f.reset_token == rtok, "Parse NEW_CONNECTION_ID");
        check(parse_frame(std::span(buf).first(len), pos, f) && f.kind == FrameKind::HandshakeDone, "Parse HANDSHAKE_DONE");
        check(parse_frame(std::span(buf).first(len), pos, f) && f.kind == FrameKind::ConnectionCloseTransport &&
              f.value == transport_error::ProtocolViolation && f.value2 == 0x06 && std::ranges::equal(f.data, as_bytes("bad")), "Parse CONNECTION_CLOSE");
        check(parse_frame(std::span(buf).first(len), pos, f) && f.kind == FrameKind::Padding && pos == len, "Parse coalesced PADDING");

        // Reject unknown frame type
        constexpr std::array<std::uint8_t, 2> bad_frame{0x3F, 0x00};
        std::size_t bpos = 0;
        check(!parse_frame(bad_frame, bpos, f), "Reject unknown QUIC frame type");
    }

    // 4. QUIC Transport Parameters round-trip + GREASE skip + invalid rejection
    {
        TransportParameters tp{};
        tp.original_destination_connection_id = ConnectionId::from_span(as_bytes("origdcid")).value();
        tp.initial_source_connection_id = ConnectionId::from_span(as_bytes("initscid")).value();
        tp.max_idle_timeout_ms = 30'000;
        tp.initial_max_data = 2 * 1024 * 1024;
        tp.initial_max_stream_data_bidi_remote = 512 * 1024;
        tp.initial_max_streams_bidi = 64;
        tp.disable_active_migration = true;
        auto encoded = encode_transport_parameters(tp);
        // Append an unknown GREASE transport parameter (id = 0x1B07, 2 bytes)
        append_varint(encoded, 0x1B07ULL);
        append_varint(encoded, 2);
        encoded.push_back(0xDE); encoded.push_back(0xAD);

        TransportParameters decoded{};
        check(decode_transport_parameters(encoded, decoded) &&
              decoded.original_destination_connection_id == tp.original_destination_connection_id &&
              decoded.initial_source_connection_id == tp.initial_source_connection_id &&
              decoded.max_idle_timeout_ms == 30'000 &&
              decoded.initial_max_data == 2 * 1024 * 1024 &&
              decoded.initial_max_stream_data_bidi_remote == 512 * 1024 &&
              decoded.initial_max_streams_bidi == 64 &&
              decoded.disable_active_migration,
              "QUIC TransportParameters round-trip preserves all values and ignores GREASE");

        // Reject max_udp_payload_size < 1200 (RFC 9000 §18.2)
        std::vector<std::uint8_t> bad_tp;
        append_varint(bad_tp, 0x03);
        append_varint(bad_tp, 2);
        append_varint(bad_tp, 1000);
        check(!decode_transport_parameters(bad_tp, decoded), "Reject max_udp_payload_size < 1200");
    }

    // 5. QUIC Packet Protection (Initial + Handshake + Coalesced + 1-RTT AES-128 & AES-256 + Key Phase Rotation)
    {
        const auto dcid_raw = from_hex("8394c8f03e515708").value();
        const auto dcid = ConnectionId::from_span(dcid_raw).value();
        const auto scid = ConnectionId::from_span(as_bytes("srv12345")).value();
        const auto init_keys = derive_initial_keys(dcid.span());

        // Cross-check RFC 9001 A.2 header mask via PacketKeys directly
        const auto sample_vec = from_hex("d1b1c98dd7689fb8ec11d242b123dc9b").value();
        std::array<std::uint8_t, 16> sample{};
        std::memcpy(sample.data(), sample_vec.data(), 16);
        check(to_lower_hex(init_keys.client.header_mask(sample)) == "437b9aec36",
              "PacketKeys::header_mask matches RFC 9001 Appendix A.2 exact bytes");

        // Build coalesced datagram: [Client Initial (pn=2)] + [Handshake (pn=0)]
        std::array<std::uint8_t, 512> dgram{};
        std::size_t p1_pn_off = 0;
        const std::string p1_payload = "CRYPTO_CLIENT_HELLO_PAYLOAD_0123456789";
        const std::size_t p1_hdr = write_long_header(dgram, PacketType::Initial, dcid, scid, {}, 2, 2, p1_payload.size(), p1_pn_off);
        std::memcpy(dgram.data() + p1_hdr, p1_payload.data(), p1_payload.size());
        const std::size_t p1_total = p1_hdr + p1_payload.size() + AeadTagSize;
        check(protect_packet(init_keys.client, std::span(dgram).first(p1_total), p1_hdr, p1_pn_off, 2, 2, p1_payload.size()),
              "Protect Client Initial packet in place");

        // Second coalesced packet: Handshake with AES-256-GCM-SHA384
        PacketKeys hs_keys{};
        std::array<std::uint8_t, 48> hs_sec{};
        for (std::size_t i = 0; i < 48; ++i) hs_sec[i] = static_cast<std::uint8_t>(i * 7 + 3);
        hs_keys.init_from_secret(CipherSuite::Aes256GcmSha384, hs_sec);
        const std::string p2_payload = "HANDSHAKE_FINISHED_PAYLOAD_ABCDEF";
        std::size_t p2_pn_off = 0;
        const std::size_t p2_hdr = write_long_header(std::span(dgram).subspan(p1_total), PacketType::Handshake, dcid, scid, {}, 0, 1, p2_payload.size(), p2_pn_off);
        std::memcpy(dgram.data() + p1_total + p2_hdr, p2_payload.data(), p2_payload.size());
        const std::size_t p2_total = p2_hdr + p2_payload.size() + AeadTagSize;
        check(protect_packet(hs_keys, std::span(dgram).subspan(p1_total, p2_total), p2_hdr, p2_pn_off, 1, 0, p2_payload.size()),
              "Protect coalesced Handshake AES-256-GCM packet in place");

        // Parse & decrypt both coalesced packets cleanly
        const std::size_t dgram_len = p1_total + p2_total;
        ParsedPacketHeader h1{};
        check(parse_packet_header(std::span(dgram).first(dgram_len), scid.len, h1) &&
              h1.type == PacketType::Initial && h1.dcid == dcid && h1.scid == scid && h1.payload_end == p1_total,
              "Parse first coalesced Initial packet boundary");
        std::uint64_t pn1 = 999;
        std::size_t off1 = 0, len1 = 0;
        check(unprotect_packet(init_keys.client, std::span(dgram).first(h1.payload_end), h1.pn_offset, 0, pn1, off1, len1) &&
              pn1 == 2 && len1 == p1_payload.size() &&
              std::ranges::equal(std::span(dgram).subspan(off1, len1), as_bytes(p1_payload)),
              "Unprotect Client Initial packet recovers exact PN and payload");

        ParsedPacketHeader h2{};
        auto tail = std::span(dgram).subspan(h1.payload_end, dgram_len - h1.payload_end);
        check(parse_packet_header(tail, scid.len, h2) && h2.type == PacketType::Handshake && h2.payload_end == p2_total,
              "Parse second coalesced Handshake packet boundary");
        std::uint64_t pn2 = 999;
        std::size_t off2 = 0, len2 = 0;
        check(unprotect_packet(hs_keys, tail.first(h2.payload_end), h2.pn_offset, 0, pn2, off2, len2) &&
              pn2 == 0 && len2 == p2_payload.size() &&
              std::ranges::equal(tail.subspan(off2, len2), as_bytes(p2_payload)),
              "Unprotect Handshake AES-256-GCM packet recovers exact PN and payload");

        // 1-RTT Short Header + Key Phase 0 -> 1 Rotation (RFC 9001 §6)
        PacketKeys app0 = init_keys.server;
        PacketKeys app1 = derive_next_key_phase(app0);
        std::array<std::uint8_t, 128> pkt1{};
        const std::string app_msg = "HTTP3_STREAM_FRAME_DATA_KEY_PHASE_1";
        std::size_t s_pn_off = 0;
        const std::size_t s_hdr = write_short_header(pkt1, scid, true, 42, 2, s_pn_off);
        std::memcpy(pkt1.data() + s_hdr, app_msg.data(), app_msg.size());
        const std::size_t s_total = s_hdr + app_msg.size() + AeadTagSize;
        check(protect_packet(app1, std::span(pkt1).first(s_total), s_hdr, s_pn_off, 2, 42, app_msg.size()),
              "Protect 1-RTT packet with rotated Key Phase 1");

        ParsedPacketHeader hs{};
        check(parse_packet_header(std::span(pkt1).first(s_total), scid.len, hs) && hs.type == PacketType::OneRtt && hs.dcid == scid,
              "Parse 1-RTT short header");
        UnprotectedHeaderInfo uinfo{};
        // Note: Header protection uses app0.hp (unchanged across key updates per RFC 9001 §6.1!)
        check(remove_header_protection(app0, std::span(pkt1).first(s_total), hs.pn_offset, 40, uinfo) &&
              uinfo.packet_number == 42 && uinfo.key_phase == true,
              "1-RTT header protection key remains valid across Key Phase 0 -> 1 update");
        std::size_t app_len = 0;
        check(!decrypt_packet_payload(app0, std::span(pkt1).first(s_total), uinfo, app_len),
              "Old key phase 0 rejects key phase 1 ciphertext");
        check(decrypt_packet_payload(app1, std::span(pkt1).first(s_total), uinfo, app_len) &&
              app_len == app_msg.size() &&
              std::ranges::equal(std::span(pkt1).subspan(uinfo.header_len, app_len), as_bytes(app_msg)),
              "Rotated key phase 1 decrypts 1-RTT payload bit-exact");
    }

    std::cout << "  [PASS] QUIC v1 Wire, Frames, Transport Parameters & Packet Crypto (RFC 9000 A.1/A.3, RFC 9001 A.2/Key-Phase, Coalesced AES-128/256-GCM)\n";
}

void test_quic_tls13_handshake() {
    using namespace quic;
    auto p256_id = std::make_shared<crypto::TlsIdentity>(crypto::generate_self_signed_p256_identity("localhost"));

    // Build an Ed25519 identity fixture to verify Ed25519 CertificateVerify signing path
    auto ed_id = std::make_shared<crypto::TlsIdentity>(*p256_id);
    ed_id->key_type = crypto::TlsKeyType::Ed25519;
    crypto::fill_random(ed_id->private_key);

    auto run_handshake = [&](const std::shared_ptr<const crypto::TlsIdentity>& id,
                             CipherSuite pref_cs, std::uint16_t share_group, bool expect_hrr) {
        TlsServerConfig scfg{};
        scfg.identity = id;
        scfg.alpn = "h3";
        scfg.local_transport_params.initial_max_data = 2 * 1024 * 1024;
        scfg.local_transport_params.initial_source_connection_id = ConnectionId::from_span(as_bytes("srv00001")).value();
        scfg.local_transport_params.original_destination_connection_id = ConnectionId::from_span(as_bytes("origdcid")).value();

        TlsClientConfig ccfg{};
        ccfg.sni = "localhost";
        ccfg.alpn = "h3";
        ccfg.preferred_cipher = pref_cs;
        ccfg.key_share_group = share_group;
        ccfg.local_transport_params.initial_max_data = 1024 * 1024;
        ccfg.local_transport_params.initial_source_connection_id = ConnectionId::from_span(as_bytes("cli00001")).value();

        Tls13QuicServer srv(scfg);
        Tls13QuicClient cli(ccfg);
        TlsClientOutput cout{};
        check(cli.start(cout) && !cout.initial_crypto.empty(), "TLS 1.3 client emits ClientHello");

        TlsHandshakeOutput sout{};
        check(srv.on_crypto_data(EncryptionLevel::Initial, cout.initial_crypto, sout),
              "TLS 1.3 server accepts ClientHello");
        check(sout.sent_hello_retry_request == expect_hrr, "HelloRetryRequest expectation matches");

        if (expect_hrr) {
            TlsClientOutput cout2{};
            check(cli.on_crypto_data(EncryptionLevel::Initial, sout.initial_crypto, cout2) &&
                  !cout2.initial_crypto.empty(), "TLS 1.3 client responds to HelloRetryRequest with CH2");
            sout = TlsHandshakeOutput{};
            check(srv.on_crypto_data(EncryptionLevel::Initial, cout2.initial_crypto, sout) &&
                  !sout.sent_hello_retry_request, "TLS 1.3 server completes ServerHello flight after HRR");
        }

        check(sout.client_handshake_keys && sout.server_handshake_keys &&
              sout.client_app_keys && sout.server_app_keys &&
              !sout.initial_crypto.empty() && !sout.handshake_crypto.empty(),
              "TLS 1.3 server derives Handshake + 1-RTT keys and emits EE/Cert/CV/Finished");

        TlsClientOutput cout3{};
        check(cli.on_crypto_data(EncryptionLevel::Initial, sout.initial_crypto, cout3) &&
              cout3.client_handshake_keys && cout3.server_handshake_keys,
              "TLS 1.3 client processes ServerHello and derives Handshake keys");
        check(cli.on_crypto_data(EncryptionLevel::Handshake, sout.handshake_crypto, cout3) &&
              cout3.handshake_complete && cout3.client_app_keys && cout3.server_app_keys &&
              !cout3.handshake_crypto.empty(),
              "TLS 1.3 client verifies Server Finished and derives 1-RTT keys");

        TlsHandshakeOutput sout2{};
        check(srv.on_crypto_data(EncryptionLevel::Handshake, cout3.handshake_crypto, sout2) &&
              sout2.handshake_complete && srv.is_complete(),
              "TLS 1.3 server verifies Client Finished and completes handshake");
        check(srv.selected_cipher() == pref_cs && cli.negotiated_cipher() == pref_cs &&
              srv.negotiated_alpn() == "h3" && cli.negotiated_alpn() == "h3" &&
              srv.client_sni() == "localhost" &&
              srv.peer_transport_params().initial_max_data == 1024 * 1024 &&
              cli.peer_transport_params().initial_max_data == 2 * 1024 * 1024,
              "Negotiated cipher, ALPN, SNI, and bidirectional QUIC transport parameters match");

        // Cross-check 1-RTT packet protection key parity: server seals -> client opens!
        const auto dcid = ConnectionId::from_span(as_bytes("cli00001")).value();
        std::array<std::uint8_t, 128> pkt{};
        const std::string payload = "HELLO_HTTP3_OVER_TLS13_1RTT";
        std::size_t pn_off = 0;
        const std::size_t hlen = write_short_header(pkt, dcid, false, 7, 1, pn_off);
        std::memcpy(pkt.data() + hlen, payload.data(), payload.size());
        const std::size_t total = hlen + payload.size() + AeadTagSize;
        check(protect_packet(*sout.server_app_keys, std::span(pkt).first(total), hlen, pn_off, 1, 7, payload.size()),
              "Server seals 1-RTT packet with derived application traffic key");
        std::uint64_t pn = 0;
        std::size_t poff = 0, plen = 0;
        check(unprotect_packet(*cout3.server_app_keys, std::span(pkt).first(total), pn_off, 0, pn, poff, plen) &&
              pn == 7 && plen == payload.size() &&
              std::ranges::equal(std::span(pkt).subspan(poff, plen), as_bytes(payload)),
              "Client opens server 1-RTT packet bit-exact (confirms full TLS 1.3 key schedule parity)");
    };

    // 1. X25519 + TLS_AES_128_GCM_SHA256 + ECDSA P-256
    run_handshake(p256_id, CipherSuite::Aes128GcmSha256, 0x001D, false);
    // 2. P-256 ECDHE + TLS_AES_256_GCM_SHA384 + ECDSA P-256
    run_handshake(p256_id, CipherSuite::Aes256GcmSha384, 0x0017, false);
    // 3. Empty key_share -> HelloRetryRequest -> X25519 + Ed25519 CertificateVerify
    run_handshake(ed_id, CipherSuite::Aes128GcmSha256, 0, true);

    // 4. Fail-closed checks: ALPN mismatch & tampered Client Finished
    {
        TlsServerConfig scfg{};
        scfg.identity = p256_id;
        scfg.alpn = "h3";
        TlsClientConfig ccfg{};
        ccfg.alpn = "h2"; // Wrong ALPN!
        Tls13QuicServer srv(scfg);
        Tls13QuicClient cli(ccfg);
        TlsClientOutput cout{};
        check(cli.start(cout), "Start wrong-ALPN client");
        TlsHandshakeOutput sout{};
        check(!srv.on_crypto_data(EncryptionLevel::Initial, cout.initial_crypto, sout) &&
              srv.quic_error_code() == transport_error::CryptoErrorBase + tls_alert::NoApplicationProtocol,
              "ALPN mismatch fails closed with no_application_protocol alert");
    }
    {
        TlsServerConfig scfg{};
        scfg.identity = p256_id;
        TlsClientConfig ccfg{};
        Tls13QuicServer srv(scfg);
        Tls13QuicClient cli(ccfg);
        TlsClientOutput cout{};
        check(cli.start(cout), "Start tamper-Finished client");
        TlsHandshakeOutput sout{};
        check(srv.on_crypto_data(EncryptionLevel::Initial, cout.initial_crypto, sout), "ServerHello succeeds");
        TlsClientOutput cout2{};
        check(cli.on_crypto_data(EncryptionLevel::Initial, sout.initial_crypto, cout2) &&
              cli.on_crypto_data(EncryptionLevel::Handshake, sout.handshake_crypto, cout2), "Client produces Finished");
        cout2.handshake_crypto.back() ^= 0xFFu; // Tamper client Finished MAC
        TlsHandshakeOutput sout2{};
        check(!srv.on_crypto_data(EncryptionLevel::Handshake, cout2.handshake_crypto, sout2) &&
              srv.quic_error_code() == transport_error::CryptoErrorBase + tls_alert::DecryptError,
              "Tampered Client Finished fails closed with decrypt_error alert");
    }

    std::cout << "  [PASS] Native TLS 1.3 QUIC Handshake (X25519/P-256, AES-128/256-GCM, ECDSA/Ed25519, HelloRetryRequest, 1-RTT Key Parity, Fail-Closed Alerts)\n";
}

void test_quic_connection_and_recovery() {
    using namespace quic;
    auto id = std::make_shared<crypto::TlsIdentity>(crypto::generate_self_signed_p256_identity("localhost"));

    // 1. End-to-end 1-RTT QUIC v1 Handshake + 512 KiB Bidirectional Stream + Flow Control + BDP Auto-Tuning
    {
        std::int64_t now = 1'000'000'000LL;
        const auto cli_cid = ConnectionId::from_span(as_bytes("cli00001")).value();
        const auto init_dcid = ConnectionId::from_span(as_bytes("initdcid")).value();
        const auto srv_cid = ConnectionId::from_span(as_bytes("srv00001")).value();

        QuicConnectionConfig ccfg{};
        ccfg.role = QuicRole::Client;
        ccfg.alpn = "h3";
        QuicConnection cli(ccfg, cli_cid, init_dcid, now);

        QuicConnectionConfig scfg{};
        scfg.role = QuicRole::Server;
        scfg.tls_identity = id;
        scfg.alpn = "h3";
        QuicConnection srv(scfg, srv_cid, init_dcid, cli_cid, now);

        auto pump_pair = [&](int rounds, std::int64_t rtt_half_ns, bool drop_every_7th = false, bool reorder = false) {
            std::uint64_t seq = 0;
            for (int r = 0; r < rounds; ++r) {
                std::vector<std::vector<std::uint8_t>> c2s, s2c;
                cli.poll_transmit(now, [&](auto dg) {
                    if (drop_every_7th && (++seq % 7 == 0)) return true;
                    c2s.emplace_back(dg.begin(), dg.end());
                    return true;
                }, 128);
                if (reorder && c2s.size() >= 2) std::swap(c2s[0], c2s[1]);
                now += rtt_half_ns;
                for (const auto& dg : c2s) check(srv.on_datagram(dg, now), "Server processes client datagram");

                srv.poll_transmit(now, [&](auto dg) {
                    if (drop_every_7th && (++seq % 7 == 0)) return true;
                    s2c.emplace_back(dg.begin(), dg.end());
                    return true;
                }, 128);
                if (reorder && s2c.size() >= 2) std::swap(s2c[0], s2c[1]);
                now += rtt_half_ns;
                for (const auto& dg : s2c) check(cli.on_datagram(dg, now), "Client processes server datagram");

                cli.on_timeout(now);
                srv.on_timeout(now);
            }
        };

        // Complete 1-RTT QUIC v1 + TLS 1.3 handshake (with 10ms simulated RTT)
        pump_pair(4, 5'000'000LL);
        check(cli.is_established() && srv.is_established(),
              "QUIC v1 client and server establish 1-RTT connection seamlessly");
        check(srv.stats().smoothed_rtt_ns > 0 && cli.stats().smoothed_rtt_ns > 0,
              "RFC 9002 RTT estimator measures live RTT during handshake");

        // Open client bidirectional stream 0, upload 512 KiB (>2x initial 256 KiB stream window), echo back 512 KiB!
        auto sid_opt = cli.open_local_bidi_stream();
        check(sid_opt.has_value() && *sid_opt == 0, "Client opens bidirectional stream 0");
        const std::uint64_t sid = *sid_opt;
        std::vector<std::uint8_t> payload(512 * 1024);
        for (std::size_t i = 0; i < payload.size(); ++i) payload[i] = static_cast<std::uint8_t>((i * 131 + 17) & 0xFFu);

        std::size_t cli_written = cli.write_stream(sid, payload, true);
        check(cli_written == payload.size(), "Client queues full 512 KiB upload on stream 0");

        std::vector<std::uint8_t> srv_got;
        bool srv_fin = false;
        std::vector<std::uint8_t> cli_got;
        bool cli_fin = false;
        bool srv_replied = false;

        for (int iter = 0; iter < 120 && !cli_fin; ++iter) {
            pump_pair(1, 5'000'000LL);
            if (!srv_fin) {
                bool fin = false;
                (void)srv.read_stream(sid, srv_got, 65536, fin);
                if (fin) {
                    srv_fin = true;
                    check(srv_got == payload, "Server receives 512 KiB QUIC upload bit-exact across flow-control updates");
                    check(srv.write_stream(sid, srv_got, true) == srv_got.size(), "Server queues 512 KiB echo response");
                    srv_replied = true;
                }
            }
            if (srv_replied && !cli_fin) {
                bool fin = false;
                (void)cli.read_stream(sid, cli_got, 65536, fin);
                if (fin) cli_fin = true;
            }
        }
        check(srv_fin && cli_fin && cli_got == payload,
              "Full-duplex 512 KiB QUIC stream crosses MAX_STREAM_DATA / MAX_DATA windows bit-exact");
        check(srv.target_stream_recv_window() > QuicConnection::InitialStreamRecvWindow &&
              srv.stats().bdp_window_grows >= 1,
              "QUIC adaptive BDP receive window auto-tunes upward on sustained upload");

        // High-pressure clamp resets BDP receive window target back to conservative 256 KiB / 1 MiB
        srv.apply_pressure(http::ServerPressureLevel::High);
        check(srv.target_stream_recv_window() == QuicConnection::InitialStreamRecvWindow &&
              srv.target_conn_recv_window() == QuicConnection::InitialConnRecvWindow,
              "QUIC ServerPressureLevel::High clamps BDP receive windows");

        // Graceful CONNECTION_CLOSE transitions peer to Draining
        cli.close(true, 0x0100, "graceful");
        pump_pair(2, 5'000'000LL);
        check(srv.is_draining() || srv.is_closed(), "Graceful CONNECTION_CLOSE drains server cleanly");
    }

    // 2. Simulated 14% Packet Loss + Reordering + RFC 9002 Loss Recovery & Retransmission + RESET_STREAM
    {
        std::int64_t now = 2'000'000'000LL;
        const auto cli_cid = ConnectionId::from_span(as_bytes("losscli1")).value();
        const auto init_dcid = ConnectionId::from_span(as_bytes("lossdcid")).value();
        const auto srv_cid = ConnectionId::from_span(as_bytes("losssrv1")).value();

        QuicConnectionConfig ccfg{};
        ccfg.role = QuicRole::Client;
        ccfg.client_preferred_cipher = CipherSuite::Aes256GcmSha384;
        ccfg.client_key_share_group = 0; // Also exercise HelloRetryRequest over full QUIC Initial transport!
        QuicConnection cli(ccfg, cli_cid, init_dcid, now);

        QuicConnectionConfig scfg{};
        scfg.role = QuicRole::Server;
        scfg.tls_identity = id;
        QuicConnection srv(scfg, srv_cid, init_dcid, cli_cid, now);

        // Complete HRR + AES-256-GCM handshake cleanly first
        for (int r = 0; r < 6 && !(cli.is_established() && srv.is_established()); ++r) {
            std::vector<std::vector<std::uint8_t>> c2s, s2c;
            cli.poll_transmit(now, [&](auto dg) { c2s.emplace_back(dg.begin(), dg.end()); return true; }, 8);
            now += 5'000'000LL;
            for (const auto& dg : c2s) check(srv.on_datagram(dg, now), "HRR server RX");
            srv.poll_transmit(now, [&](auto dg) { s2c.emplace_back(dg.begin(), dg.end()); return true; }, 8);
            now += 5'000'000LL;
            for (const auto& dg : s2c) check(cli.on_datagram(dg, now), "HRR client RX");
        }
        check(cli.is_established() && srv.is_established(),
              "QUIC v1 completes HelloRetryRequest + AES-256-GCM handshake seamlessly");

        // Now send 128 KiB over a lossy (every 7th datagram dropped) & reordered channel!
        const std::uint64_t sid = cli.open_local_bidi_stream().value();
        std::vector<std::uint8_t> lossy_data(128 * 1024);
        for (std::size_t i = 0; i < lossy_data.size(); ++i) lossy_data[i] = static_cast<std::uint8_t>((i * 53 + 9) & 0xFFu);
        check(cli.write_stream(sid, lossy_data, true) == lossy_data.size(), "Queue 128 KiB over lossy channel");

        std::vector<std::uint8_t> srv_got;
        bool srv_fin = false;
        std::uint64_t drop_counter = 0;
        for (int iter = 0; iter < 180 && !srv_fin; ++iter) {
            std::vector<std::vector<std::uint8_t>> c2s, s2c;
            cli.poll_transmit(now, [&](auto dg) {
                if ((++drop_counter % 7) == 3) return true; // Drop ~14% of client datagrams!
                c2s.emplace_back(dg.begin(), dg.end());
                return true;
            }, 8);
            if (c2s.size() >= 2) std::swap(c2s[0], c2s[1]); // Out-of-order delivery!
            now += 10'000'000LL;
            for (const auto& dg : c2s) check(srv.on_datagram(dg, now), "Lossy server RX");

            srv.poll_transmit(now, [&](auto dg) { s2c.emplace_back(dg.begin(), dg.end()); return true; }, 8);
            now += 10'000'000LL;
            for (const auto& dg : s2c) check(cli.on_datagram(dg, now), "Lossy client RX");

            // Advance PTO / loss timers when idle
            const auto dl = cli.next_deadline_ns();
            if (dl > now && c2s.empty()) now = dl;
            cli.on_timeout(now);
            srv.on_timeout(now);

            bool fin = false;
            (void)srv.read_stream(sid, srv_got, 65536, fin);
            if (fin) srv_fin = true;
        }
        check(srv_fin && srv_got == lossy_data && cli.stats().packets_lost >= 1,
              "RFC 9002 loss detection + PTO recovery delivers 128 KiB bit-exact under 14% packet loss and reordering");

        // Verify RESET_STREAM event propagation
        const std::uint64_t sid2 = cli.open_local_bidi_stream().value();
        (void)cli.write_stream(sid2, as_bytes("partial"), false);
        cli.reset_stream(sid2, 0x010C);
        bool saw_reset = false;
        for (int r = 0; r < 6 && !saw_reset; ++r) {
            std::vector<std::vector<std::uint8_t>> c2s;
            cli.poll_transmit(now, [&](auto dg) { c2s.emplace_back(dg.begin(), dg.end()); return true; }, 8);
            now += 5'000'000LL;
            for (const auto& dg : c2s) check(srv.on_datagram(dg, now), "Server RX reset");
            for (const auto& ev : srv.take_stream_events()) {
                if (ev.stream_id == sid2 && ev.reset_by_peer && ev.peer_error_code == 0x010C) saw_reset = true;
            }
        }
        check(saw_reset, "RESET_STREAM propagates exact application error code to peer");
    }

    std::cout << "  [PASS] QUIC v1 Connection & RFC 9002 Recovery (1-RTT Handshake, HRR+AES-256, 512KB Flow-Control+BDP, 14% Loss+Reordering Retransmit, RESET_STREAM, Close)\n";
}

void test_http3_qpack_and_connection() {
    using namespace http3;
    using namespace quic;

    // 1. RFC 9204 QPACK Static Table & Stateless Field Section Codec
    {
        const auto st = qpack::static_table();
        check(st.size() == 99 &&
              st[0].name == ":authority" &&
              st[17].name == ":method" && st[17].value == "GET" &&
              st[25].name == ":status" && st[25].value == "200" &&
              st[61].name == "x-content-type-options" && st[61].value == "nosniff" &&
              st[70].name == ":status" && st[70].value == "425" &&
              st[86].name == "early-data" && st[86].value == "1" &&
              st[97].name == "x-frame-options" && st[97].value == "deny" &&
              st[98].name == "x-frame-options" && st[98].value == "sameorigin",
              "QPACK RFC 9204 Appendix A static table indices match spec");

        std::vector<std::uint8_t> block;
        qpack::ResponseEncoder enc(block);
        check(enc.begin(200) &&
              enc.append("content-type", "text/html; charset=utf-8") &&
              enc.append("content-length", "42") &&
              enc.append("Set-Cookie", "sid=secret; HttpOnly; Secure") &&
              enc.append("X-Custom-Header", "hello-h3") &&
              enc.append_static_security_headers(),
              "QPACK ResponseEncoder encodes standard, sensitive, custom and pre-encoded security headers");

        std::vector<qpack::Header> decoded;
        check(qpack::decode_field_section(block, decoded) == qpack::DecodeStatus::Ok,
              "QPACK decode_field_section round-trips ResponseEncoder output");
        auto find_hdr = [&](std::string_view name) -> const qpack::Header* {
            for (const auto& h : decoded) if (h.name == name) return &h;
            return nullptr;
        };
        check(find_hdr(":status") && find_hdr(":status")->value == "200" &&
              find_hdr("content-type") && find_hdr("content-type")->value == "text/html; charset=utf-8" &&
              find_hdr("content-length") && find_hdr("content-length")->value == "42" &&
              find_hdr("set-cookie") && find_hdr("set-cookie")->never_index &&
              find_hdr("x-custom-header") && find_hdr("x-custom-header")->value == "hello-h3" &&
              find_hdr("x-content-type-options") && find_hdr("x-content-type-options")->value == "nosniff" &&
              find_hdr("x-frame-options") && find_hdr("x-frame-options")->value == "DENY" &&
              find_hdr("referrer-policy") && find_hdr("referrer-policy")->value == "same-origin" &&
              find_hdr("content-security-policy") && find_hdr("content-security-policy")->value == http::kStaticCspHeader,
              "QPACK decoded response headers match HTTP/1.1 & HTTP/2 security header parity");

        // Huffman-encoded literal name + value decoding (RFC 9204 §4.5.6: "www.example.com" = f1e3c2e5f23a6ba0ab90f4ff)
        // Name "x-h": raw len 3; Value Huffman "www.example.com" (12 bytes):
        const std::vector<std::uint8_t> huff_block{
            0x00, 0x00,             // RIC=0, DeltaBase=0
            0x50,                   // 01 | N=0 | T=1 | idx=0 (:authority)
            0x8C,                   // H=1 | len=12
            0xF1, 0xE3, 0xC2, 0xE5, 0xF2, 0x3A, 0x6B, 0xA0, 0xAB, 0x90, 0xF4, 0xFF
        };
        check(qpack::decode_field_section(huff_block, decoded) == qpack::DecodeStatus::Ok &&
              decoded.size() == 1 && decoded[0].name == ":authority" && decoded[0].value == "www.example.com",
              "QPACK decoder decodes RFC 7541 Huffman strings via shared consteval automaton");

        // Reject non-zero Required Insert Count & dynamic table references cleanly
        const std::vector<std::uint8_t> bad_ric{0x01, 0x00, 0xC0 | 25};
        check(qpack::decode_field_section(bad_ric, decoded) == qpack::DecodeStatus::DecompressionFailed,
              "QPACK rejects non-zero Required Insert Count when dynamic table capacity is 0");
        const std::vector<std::uint8_t> bad_dyn{0x00, 0x00, 0x80}; // T=0 dynamic indexed
        check(qpack::decode_field_section(bad_dyn, decoded) == qpack::DecodeStatus::DecompressionFailed,
              "QPACK rejects dynamic indexed references when dynamic table capacity is 0");
        const std::vector<std::uint8_t> bad_postbase{0x00, 0x00, 0x10};
        check(qpack::decode_field_section(bad_postbase, decoded) == qpack::DecodeStatus::DecompressionFailed,
              "QPACK rejects post-base references when dynamic table capacity is 0");
    }

    // 2. Full End-to-End RFC 9114 HTTP/3 Connection over Native QUIC v1
    {
        auto id = std::make_shared<crypto::TlsIdentity>(crypto::generate_self_signed_p256_identity("localhost"));
        std::int64_t now = 3'000'000'000LL;
        const auto cli_cid = ConnectionId::from_span(as_bytes("h3cli001")).value();
        const auto init_dcid = ConnectionId::from_span(as_bytes("h3dcid01")).value();
        const auto srv_cid = ConnectionId::from_span(as_bytes("h3srv001")).value();

        QuicConnectionConfig ccfg{};
        ccfg.role = QuicRole::Client;
        ccfg.alpn = "h3";
        ClientConnection cli(ccfg, cli_cid, init_dcid, now);

        QuicConnectionConfig scfg{};
        scfg.role = QuicRole::Server;
        scfg.tls_identity = id;
        scfg.alpn = "h3";
        ServerConnection srv(scfg, srv_cid, init_dcid, cli_cid, now);

        // Prepare temporary 128 KiB file for paced sendfile_fd & mid-stream revocation test
        const auto tmp_dir = std::filesystem::temp_directory_path() /
                             std::format("fsus-h3-test-{}", monotonic_ns());
        std::filesystem::create_directories(tmp_dir);
        struct DirCleanup {
            std::filesystem::path p;
            ~DirCleanup() { std::error_code ec; std::filesystem::remove_all(p, ec); }
        } cleanup{tmp_dir};
        const auto file_path = tmp_dir / "asset.bin";
        std::vector<std::uint8_t> file_bytes(128 * 1024);
        for (std::size_t i = 0; i < file_bytes.size(); ++i) file_bytes[i] = static_cast<std::uint8_t>((i * 29 + 7) & 0xFFu);
        {
            std::ofstream ofs(file_path, std::ios::binary);
            ofs.write(reinterpret_cast<const char*>(file_bytes.data()), static_cast<std::streamsize>(file_bytes.size()));
        }

        std::atomic<bool> file_valid_flag{true};
        std::optional<std::uint64_t> deferred_sid;

        ServerConnection::Dispatch dispatch = [&](std::uint64_t sid, http::Request& req) -> std::optional<http::Response> {
            check(req.is_https && req.scheme == "https", "HTTP/3 requests always carry is_https=true and scheme=https");
            req.trace_id = "h3-trace-001";
            if (req.path == "/hello") {
                const auto name = req.query_bounded("who", 32).value_or("world");
                const auto ck = req.cookie("session").value_or("none");
                http::Response r;
                r.status = 200;
                r.use_static_security_headers = true;
                r.content_type = "text/plain; charset=utf-8";
                const std::string body = std::format("hi:{}:{}", name, ck);
                r.owned_body.assign(body.begin(), body.end());
                return r;
            }
            if (req.path == "/echo") {
                http::Response r;
                r.status = 200;
                r.content_type = "application/octet-stream";
                r.owned_body = std::move(req.body);
                return r;
            }
            if (req.path == "/deferred") {
                deferred_sid = sid;
                return std::nullopt;
            }
            if (req.path == "/asset" || req.path == "/asset-revoke") {
                const bool revocable = (req.path == "/asset-revoke");
                auto dir = sys::DirFd::open_dir(tmp_dir.string());
                int fd = dir.open_readonly_no_follow("asset.bin").release();
                check(fd >= 0, "Open temporary H3 sendfile asset");
                http::Response r;
                r.status = 200;
                r.content_type = "application/octet-stream";
                r.sendfile_fd = fd;
                r.sendfile_offset = 0;
                r.sendfile_length = file_bytes.size();
                r.sendfile_burst_bytes = 32 * 1024;
                r.sendfile_pace_bytes_per_sec = 512 * 1024;
                if (revocable) {
                    r.sendfile_still_valid = [&]() { return file_valid_flag.load(std::memory_order_relaxed); };
                }
                return r;
            }
            http::Response nf;
            nf.status = 404;
            nf.content_type = "text/plain";
            return nf;
        };

        auto pump = [&](int rounds, std::int64_t step_ns = 5'000'000LL) {
            for (int r = 0; r < rounds; ++r) {
                std::vector<std::vector<std::uint8_t>> c2s, s2c;
                cli.poll_transmit(now, [&](auto dg) { c2s.emplace_back(dg.begin(), dg.end()); return true; }, 64);
                now += step_ns;
                for (const auto& dg : c2s) check(srv.on_datagram(dg, now, dispatch), "H3 server RX");
                srv.poll_transmit(now, [&](auto dg) { s2c.emplace_back(dg.begin(), dg.end()); return true; }, 64);
                now += step_ns;
                for (const auto& dg : s2c) check(cli.on_datagram(dg, now), "H3 client RX");
                cli.on_timeout(now);
                srv.on_timeout(now);
            }
        };

        // Handshake + HTTP/3 SETTINGS exchange
        pump(5);
        check(cli.is_established() && srv.is_established() && cli.peer_settings_received(),
              "HTTP/3 client & server establish QUIC v1 and exchange Control SETTINGS");

        // GREASE uni stream + GET with GREASE frame, query, cookies + HEAD + POST with trailers
        check(cli.send_grease_uni_stream(), "Client sends RFC 9114 §6.2 GREASE unidirectional stream");

        const std::array<std::pair<std::string_view, std::string_view>, 1> get_hdrs{{{"cookie", "session=abc123"}}};
        const auto s_get = cli.send_request("GET", "localhost", "/hello?who=h3", get_hdrs, {}, {}, true).value();
        const auto s_head = cli.send_request("HEAD", "localhost", "/hello?who=head").value();

        const std::string post_str = "h3-payload-with-trailers";
        const std::array<std::pair<std::string_view, std::string_view>, 1> trl{{{"x-checksum", "ok"}}};
        const auto s_post = cli.send_request("POST", "localhost", "/echo", {}, as_bytes(post_str), trl).value();

        const auto s_def = cli.send_request("GET", "localhost", "/deferred").value();

        // 8 concurrent multiplexed GET streams over the SAME QUIC connection!
        std::vector<std::uint64_t> mux_sids;
        for (int i = 0; i < 8; ++i) {
            const std::string p = std::format("/hello?who=m{}", i);
            mux_sids.push_back(cli.send_request("GET", "localhost", p).value());
        }

        // Declared Content-Length > 24 MiB -> early HTTP 413 rejection!
        const std::array<std::pair<std::string_view, std::string_view>, 1> huge_cl{{{"content-length", "30000000"}}};
        const auto s_413 = cli.send_request("POST", "localhost", "/echo", huge_cl).value();

        pump(12);

        const auto* r_get = cli.response(s_get);
        check(r_get && r_get->complete && r_get->status == 200 &&
              std::string_view(reinterpret_cast<const char*>(r_get->body.data()), r_get->body.size()) == "hi:h3:abc123",
              "HTTP/3 GET with GREASE frame, query string, and cookie returns 200 with exact body");
        auto has_resp_hdr = [](const ClientConnection::ResponseView* rv, std::string_view k, std::string_view v) {
            if (!rv) return false;
            for (const auto& h : rv->headers) if (h.name == k && h.value == v) return true;
            return false;
        };
        check(has_resp_hdr(r_get, "x-frame-options", "DENY") &&
              has_resp_hdr(r_get, "x-content-type-options", "nosniff") &&
              has_resp_hdr(r_get, "strict-transport-security", http::kStaticHstsHeader) &&
              has_resp_hdr(r_get, "x-fsus-trace-id", "h3-trace-001"),
              "HTTP/3 responses inject static security headers, HSTS, and X-Fsus-Trace-Id");

        const auto* r_head = cli.response(s_head);
        check(r_head && r_head->complete && r_head->status == 200 && r_head->body.empty() &&
              has_resp_hdr(r_head, "content-length", "12"),
              "HTTP/3 HEAD emits Content-Length with zero body bytes");

        const auto* r_post = cli.response(s_post);
        check(r_post && r_post->complete && r_post->status == 200 &&
              std::string_view(reinterpret_cast<const char*>(r_post->body.data()), r_post->body.size()) == post_str,
              "HTTP/3 POST with DATA + trailing HEADERS echoes body bit-exact");

        const auto* r_413 = cli.response(s_413);
        check(r_413 && r_413->complete && r_413->status == 413,
              "HTTP/3 rejects oversize declared Content-Length early with HTTP 413");

        for (int i = 0; i < 8; ++i) {
            const auto* rm = cli.response(mux_sids[static_cast<std::size_t>(i)]);
            const std::string exp = std::format("hi:m{}:none", i);
            check(rm && rm->complete && rm->status == 200 &&
                  std::string_view(reinterpret_cast<const char*>(rm->body.data()), rm->body.size()) == exp,
                  "HTTP/3 multiplexes 8 concurrent streams concurrently over 1 QUIC connection");
        }

        // Complete async deferred stream
        check(deferred_sid.has_value() && *deferred_sid == s_def, "HTTP/3 offloads deferred request without blocking");
        {
            http::Response dr;
            dr.status = 200;
            dr.content_type = "text/plain";
            const std::string db = "async-h3-done";
            dr.owned_body.assign(db.begin(), db.end());
            check(srv.complete(s_def, std::move(dr), ResponseMeta{"h3-async", {}}), "Server completes deferred H3 stream");
        }
        pump(6);
        const auto* r_def = cli.response(s_def);
        check(r_def && r_def->complete && r_def->status == 200 &&
              std::string_view(reinterpret_cast<const char*>(r_def->body.data()), r_def->body.size()) == "async-h3-done",
              "Client receives async deferred HTTP/3 response");

        // 256 KiB POST binary upload + echo + 128 KiB paced sendfile_fd + mid-stream revocation
        std::vector<std::uint8_t> big_post(256 * 1024);
        for (std::size_t i = 0; i < big_post.size(); ++i) big_post[i] = static_cast<std::uint8_t>((i * 41 + 3) & 0xFFu);
        const auto s_big = cli.send_request("POST", "localhost", "/echo", {}, big_post).value();
        const auto s_file = cli.send_request("GET", "localhost", "/asset").value();
        const auto s_rev = cli.send_request("GET", "localhost", "/asset-revoke").value();

        pump(2, 5'000'000LL);
        file_valid_flag.store(false, std::memory_order_relaxed); // Revoke mid-transfer!
        pump(45, 8'000'000LL);

        const auto* r_big = cli.response(s_big);
        check(r_big && r_big->complete && r_big->status == 200 && r_big->body == big_post,
              "HTTP/3 256 KiB binary POST upload/echo succeeds bit-exact");
        const auto* r_file = cli.response(s_file);
        check(r_file && r_file->complete && r_file->status == 200 && r_file->body == file_bytes,
              "HTTP/3 128 KiB burst+paced sendfile_fd streams bit-exact");
        const auto* r_rev = cli.response(s_rev);
        check(r_rev && r_rev->reset && r_rev->reset_error_code == h3_error::InternalError,
              "HTTP/3 mid-stream sendfile_still_valid revocation resets stream with H3_INTERNAL_ERROR");

        // RFC 9114 §5.2 GOAWAY: client sees GOAWAY limit and new requests are rejected with H3_REQUEST_REJECTED
        srv.goaway();
        pump(4);
        check(cli.peer_goaway_id().has_value() && *cli.peer_goaway_id() == s_rev + 4,
              "HTTP/3 server GOAWAY advertises exact next client bidirectional stream ID");
        const auto s_after = cli.send_request("GET", "localhost", "/hello").value();
        pump(4);
        const auto* r_after = cli.response(s_after);
        check(r_after && r_after->reset && r_after->reset_error_code == h3_error::RequestRejected,
              "HTTP/3 rejects requests >= GOAWAY stream ID with H3_REQUEST_REJECTED (0x010B)");
    }

    std::cout << "  [PASS] HTTP/3 & QPACK (RFC 9204 Static/Huffman/Security, RFC 9114 SETTINGS/GREASE/Trailers/413/8-Mux/256KB-POST/Sendfile+Revoke/GOAWAY)\n";
}

void test_http3_integrated_pipeline() {
    using namespace http3;
    using namespace quic;

    auto id = std::make_shared<crypto::TlsIdentity>(crypto::generate_self_signed_p256_identity("localhost"));

    // Prepare temp directory with 128 KiB asset + 2 MiB POST payload + PEM CA cert for strict curl --cacert verification
    const auto tmp_dir = std::filesystem::temp_directory_path() /
                         std::format("fsus-h3-live-{}", monotonic_ns());
    std::filesystem::create_directories(tmp_dir);
    struct DirCleanup {
        std::filesystem::path p;
        ~DirCleanup() { std::error_code ec; std::filesystem::remove_all(p, ec); }
    } cleanup{tmp_dir};

    const auto cert_pem_path = tmp_dir / "ca.pem";
    {
        const std::string pem = crypto::encode_der_cert_to_pem(id->cert_chain_der[0]);
        std::ofstream ofs(cert_pem_path, std::ios::binary);
        ofs.write(pem.data(), static_cast<std::streamsize>(pem.size()));
    }

    std::vector<std::uint8_t> asset_bytes(128 * 1024);
    for (std::size_t i = 0; i < asset_bytes.size(); ++i) {
        asset_bytes[i] = static_cast<std::uint8_t>((i * 67 + 13) & 0xFFu);
    }
    {
        std::ofstream ofs(tmp_dir / "asset.bin", std::ios::binary);
        ofs.write(reinterpret_cast<const char*>(asset_bytes.data()), static_cast<std::streamsize>(asset_bytes.size()));
    }

    const std::string big_text = [] {
        std::string s;
        s.reserve(24 * 1024);
        for (int i = 0; i < 600; ++i) s += "FsusBlogV3-Native-QUIC-TLS13-HTTP3-Gzip-Line-0123456789\n";
        return s;
    }();

    http::Router router;
    router.add(http::Method::Get, "/hello", [](const http::Request& req) {
        const auto who = req.query_bounded("who", 32).value_or("world");
        auto r = http::Response::text(std::format("h3-ok:{}:{}", who, req.is_https ? "https" : "http"), 200);
        return r;
    }, http::RouteMetadata{.nonblocking_fast_path = true});

    router.add(http::Method::Get, "/bigtext", [&big_text](const http::Request&) {
        auto r = http::Response::text(big_text, 200);
        r.allow_dynamic_gzip = true;
        return r;
    }, http::RouteMetadata{.nonblocking_fast_path = true});

    router.add(http::Method::Post, "/echo", [](const http::Request& req) {
        http::Response r;
        r.status = 200;
        r.content_type = "application/octet-stream";
        r.owned_body = req.body;
        return r;
    });

    router.add(http::Method::Get, "/asset", [&tmp_dir, &asset_bytes](const http::Request&) {
        auto dir = sys::DirFd::open_dir(tmp_dir.string());
        int fd = dir.open_readonly_no_follow("asset.bin").release();
        http::Response r;
        r.status = 200;
        r.content_type = "application/octet-stream";
        r.sendfile_fd = fd;
        r.sendfile_offset = 0;
        r.sendfile_length = asset_bytes.size();
        r.sendfile_burst_bytes = 32 * 1024;
        r.sendfile_pace_bytes_per_sec = 4 * 1024 * 1024;
        return r;
    });

    router.add(http::Method::Get, "/worker", [](const http::Request& req) {
        return http::Response::text(std::format("worker-ok:{}", req.is_https ? "https" : "http"), 200);
    }, http::RouteMetadata{.nonblocking_fast_path = false});

    http::RequestPipelineConfig cfg{};
    cfg.enable_http2 = true;
    cfg.enable_http3 = true;
    cfg.tls_identity = id;
    cfg.advertise_alt_svc = true;
    cfg.adaptive_transport = true;
    cfg.query_rate_per_sec = 5000;

    http::HttpServer server(router, std::move(cfg));
    server.bind_and_start("127.0.0.1", 0, 2);
    const std::uint16_t tcp_port = server.bound_port();
    const std::uint16_t h3_port = server.bound_http3_port();
    check(tcp_port > 0 && h3_port > 0, "HttpServer binds both TCP (H1/H2) and UDP (HTTP/3) listeners");

    // 1. Verify TCP HTTP/1.1 advertises Alt-Svc: h3=":PORT"; ma=86400
    {
        auto sock = sys::BlockingSocket::connect_tcp("127.0.0.1", tcp_port, 2000);
        const std::string req = std::format("GET /hello?who=h1 HTTP/1.1\r\nHost: 127.0.0.1:{}\r\nConnection: close\r\n\r\n", tcp_port);
        sock.write_all(as_bytes(req));
        std::string resp;
        std::array<std::uint8_t, 4096> buf{};
        for (;;) {
            const auto n = sock.read_some(buf);
            if (n == 0) break;
            resp.append(reinterpret_cast<const char*>(buf.data()), n);
        }
        const std::string expected_alt = std::format("Alt-Svc: h3=\":{}\"; ma=86400\r\n", h3_port);
        check(resp.contains("HTTP/1.1 200 OK\r\n") && resp.contains(expected_alt) && resp.contains("h3-ok:h1:http"),
              "HTTP/1.1 advertises live HTTP/3 Alt-Svc header on shared server");
    }

    // 2. Native UDP Loopback HTTP/3 Client vs Live HttpServer (runs unconditionally on ALL platforms/CI!)
    {
        int cfd = sys::create_nonblocking_udp_client(false);
        check(cfd >= 0, "Create nonblocking UDP loopback client socket");
        struct FdGuard { int fd; ~FdGuard() { if (fd >= 0) sys::close_fd(fd); } } guard{cfd};
        const auto srv_ep = sys::udp_endpoint_from_ip("127.0.0.1", h3_port).value();

        const auto cli_cid = ConnectionId::from_span(as_bytes("loopcli1")).value();
        const auto init_dcid = ConnectionId::from_span(as_bytes("loopdcid")).value();
        QuicConnectionConfig ccfg{};
        ccfg.role = QuicRole::Client;
        ccfg.alpn = "h3";
        ccfg.client_sni = "localhost";
        ClientConnection cli(ccfg, cli_cid, init_dcid, monotonic_ns());

        std::array<std::uint8_t, 2048> rx{};
        auto pump_udp = [&](int wait_ms) {
            const std::int64_t now = monotonic_ns();
            cli.poll_transmit(now, [&](std::span<const std::uint8_t> dg) {
                bool wb = false;
                return sys::udp_sendto_nonblocking(cfd, dg, srv_ep, wb) > 0;
            }, 64);
            const std::int64_t deadline = monotonic_ns() + static_cast<std::int64_t>(wait_ms) * 1'000'000LL;
            while (monotonic_ns() < deadline) {
                bool wb = false;
                sys::UdpEndpoint from{};
                const auto nr = sys::udp_recvfrom_nonblocking(cfd, rx, from, wb);
                if (nr > 0) {
                    check(cli.on_datagram(std::span(rx).first(static_cast<std::size_t>(nr)), monotonic_ns()),
                          "Live UDP HTTP/3 client RX");
                    cli.poll_transmit(monotonic_ns(), [&](std::span<const std::uint8_t> dg) {
                        bool swb = false;
                        return sys::udp_sendto_nonblocking(cfd, dg, srv_ep, swb) > 0;
                    }, 64);
                    continue;
                }
                cli.on_timeout(monotonic_ns());
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        };

        for (int tries = 0; tries < 40 && !(cli.is_established() && cli.peer_settings_received()); ++tries) {
            pump_udp(10);
        }
        check(cli.is_established() && cli.peer_settings_received(),
              "Live UDP loopback HTTP/3 client completes QUIC v1 + TLS 1.3 handshake with HttpServer");

        const std::string auth = std::format("127.0.0.1:{}", h3_port);
        const auto s_fast = cli.send_request("GET", auth, "/hello?who=udp").value();
        const auto s_work = cli.send_request("GET", auth, "/worker").value();
        const auto s_head = cli.send_request("HEAD", auth, "/hello?who=head").value();
        const auto s_asset = cli.send_request("GET", auth, "/asset").value();
        const std::array<std::pair<std::string_view, std::string_view>, 1> ed_hdr{{{"early-data", "1"}}};
        const auto s_425 = cli.send_request("POST", auth, "/echo", ed_hdr, as_bytes("0rtt-mutation")).value();

        std::vector<std::uint8_t> post_bin(256 * 1024);
        for (std::size_t i = 0; i < post_bin.size(); ++i) post_bin[i] = static_cast<std::uint8_t>((i * 19 + 5) & 0xFFu);
        const auto s_post = cli.send_request("POST", auth, "/echo", {}, post_bin).value();

        std::vector<std::uint64_t> mux;
        for (int i = 0; i < 8; ++i) {
            mux.push_back(cli.send_request("GET", auth, std::format("/hello?who=u{}", i)).value());
        }

        auto all_done = [&]() {
            auto ok_s = [&](std::uint64_t sid) {
                const auto* rv = cli.response(sid);
                return rv && rv->complete;
            };
            if (!ok_s(s_fast) || !ok_s(s_work) || !ok_s(s_head) || !ok_s(s_asset) || !ok_s(s_425) || !ok_s(s_post)) return false;
            for (auto sid : mux) if (!ok_s(sid)) return false;
            return true;
        };
        for (int tries = 0; tries < 150 && !all_done(); ++tries) pump_udp(10);
        check(all_done(), "Live UDP HTTP/3 pipeline completes fast-path, worker, HEAD, sendfile, 256KB POST, 8-mux and 425 Early-Data");

        const auto* r_fast = cli.response(s_fast);
        check(r_fast->status == 200 &&
              std::string_view(reinterpret_cast<const char*>(r_fast->body.data()), r_fast->body.size()) == "h3-ok:udp:https",
              "Live UDP HTTP/3 fast-path GET returns exact HTTPS response");
        const auto* r_work = cli.response(s_work);
        check(r_work->status == 200 &&
              std::string_view(reinterpret_cast<const char*>(r_work->body.data()), r_work->body.size()) == "worker-ok:https",
              "Live UDP HTTP/3 offloads non-fast-path route cleanly through WorkPool");
        check(cli.response(s_head)->status == 200 && cli.response(s_head)->body.empty(),
              "Live UDP HTTP/3 HEAD returns empty body");
        check(cli.response(s_asset)->status == 200 && cli.response(s_asset)->body == asset_bytes,
              "Live UDP HTTP/3 streams 128 KiB paced sendfile_fd bit-exact");
        check(cli.response(s_post)->status == 200 && cli.response(s_post)->body == post_bin,
              "Live UDP HTTP/3 echoes 256 KiB binary POST bit-exact");
        check(cli.response(s_425)->status == 425,
              "RFC 8470 Early-Data: 1 on POST returns 425 Too Early over live HTTP/3");
    }

    // 3. REAL Third-Party Interop with HTTP/3-enabled curl (ngtcp2 + nghttp3 + OpenSSL 3.6) when installed!
    std::string h3_curl;
    auto probe_curl = [](const std::string& bin) -> bool {
        if (bin.empty()) return false;
        const std::array<std::string, 1> args{"--version"};
        const auto res = sys::run_subprocess(bin, args, {}, {}, 3000);
        if (res.exit_code != 0) return false;
        const std::string_view out(reinterpret_cast<const char*>(res.stdout_bytes.data()), res.stdout_bytes.size());
        return out.contains("HTTP3");
    };
    if (auto env_c = sys::getenv_opt("FSUSBLOG_H3_CURL"); env_c && probe_curl(*env_c)) {
        h3_curl = *env_c;
    } else if (probe_curl("/opt/homebrew/opt/curl/bin/curl")) {
        h3_curl = "/opt/homebrew/opt/curl/bin/curl";
    } else if (probe_curl("curl")) {
        h3_curl = "curl";
    }

    bool ran_real_curl_h3 = false;
    if (!h3_curl.empty()) {
        ran_real_curl_h3 = true;
        const std::string base = std::format("https://127.0.0.1:{}", h3_port);

        // 3a. Strict --cacert GET /hello + response headers verification
        {
            const std::vector<std::string> args{
                "-q", "--silent", "--show-error", "--http3-only", "--noproxy", "*",
                "--cacert", cert_pem_path.string(),
                "-i", "--write-out", "\n__META__ %{http_version} %{http_code}",
                base + "/hello?who=ngtcp2"
            };
            const auto res = sys::run_subprocess(h3_curl, args, {}, {}, 10'000);
            const std::string_view out(reinterpret_cast<const char*>(res.stdout_bytes.data()), res.stdout_bytes.size());
            const std::string_view err(reinterpret_cast<const char*>(res.stderr_bytes.data()), res.stderr_bytes.size());
            check(res.exit_code == 0 && out.contains("h3-ok:ngtcp2:https") &&
                  out.contains("__META__ 3 200") &&
                  out.contains("strict-transport-security:") &&
                  out.contains("x-frame-options: DENY") &&
                  out.contains("x-content-type-options: nosniff"),
                  std::format("Real curl --http3-only GET interop failed (rc={}, err={})", res.exit_code, err));
        }

        // 3b. Dynamic gzip (--compressed) + 128 KiB sendfile asset
        {
            const std::vector<std::string> args{
                "-q", "--silent", "--show-error", "--http3-only", "--noproxy", "*",
                "--cacert", cert_pem_path.string(), "--compressed",
                base + "/bigtext"
            };
            const auto res = sys::run_subprocess(h3_curl, args, {}, {}, 10'000);
            const std::string_view out(reinterpret_cast<const char*>(res.stdout_bytes.data()), res.stdout_bytes.size());
            check(res.exit_code == 0 && out == big_text,
                  "Real curl --http3-only --compressed receives dynamic gzip response bit-exact");
        }
        {
            const std::vector<std::string> args{
                "-q", "--silent", "--show-error", "--http3-only", "--noproxy", "*",
                "--cacert", cert_pem_path.string(),
                base + "/asset"
            };
            const auto res = sys::run_subprocess(h3_curl, args, {}, {}, 10'000);
            check(res.exit_code == 0 && res.stdout_bytes == asset_bytes,
                  "Real curl --http3-only downloads 128 KiB paced sendfile_fd bit-exact");
        }

        // 3c. 2 MiB binary POST upload/echo over real ngtcp2 + nghttp3 (proves multi-MB flow control & BDP!)
        {
            const auto post_path = tmp_dir / "post2m.bin";
            std::vector<std::uint8_t> post2m(2 * 1024 * 1024);
            for (std::size_t i = 0; i < post2m.size(); ++i) post2m[i] = static_cast<std::uint8_t>((i * 89 + 11) & 0xFFu);
            {
                std::ofstream ofs(post_path, std::ios::binary);
                ofs.write(reinterpret_cast<const char*>(post2m.data()), static_cast<std::streamsize>(post2m.size()));
            }
            const std::vector<std::string> args{
                "-q", "--silent", "--show-error", "--http3-only", "--noproxy", "*",
                "--cacert", cert_pem_path.string(),
                "-X", "POST", "--data-binary", "@" + post_path.string(),
                base + "/echo"
            };
            const auto res = sys::run_subprocess(h3_curl, args, {}, {}, 20'000);
            check(res.exit_code == 0 && res.stdout_bytes == post2m,
                  "Real curl --http3-only uploads and echoes 2 MiB binary body bit-exact");
        }

        // 3d. 16 parallel HTTP/3 requests multiplexed over ONE QUIC connection + RFC 8470 Early-Data 425
        {
            std::vector<std::string> args{
                "-q", "--silent", "--show-error", "--http3-only", "--noproxy", "*",
                "--cacert", cert_pem_path.string(),
                "--parallel", "--parallel-max", "8",
                "--write-out", "%{http_version} %{http_code} %{num_connects}\n"
            };
            for (int i = 0; i < 16; ++i) {
                args.push_back("--url");
                args.push_back(std::format("{}/hello?who=p{}", base, i));
                args.push_back("--output");
                args.push_back("/dev/null");
            }
            const auto res = sys::run_subprocess(h3_curl, args, {}, {}, 15'000);
            const std::string_view out(reinterpret_cast<const char*>(res.stdout_bytes.data()), res.stdout_bytes.size());
            std::size_t ok_lines = 0;
            std::size_t total_connects = 0;
            std::size_t pos = 0;
            while (pos < out.size()) {
                const auto nl = out.find('\n', pos);
                const auto line = out.substr(pos, nl == std::string_view::npos ? out.size() - pos : nl - pos);
                pos = (nl == std::string_view::npos) ? out.size() : nl + 1;
                if (line.starts_with("3 200 ")) {
                    ++ok_lines;
                    int c = 0;
                    (void)std::from_chars(line.data() + 6, line.data() + line.size(), c);
                    total_connects += static_cast<std::size_t>(std::max(0, c));
                }
            }
            check(res.exit_code == 0 && ok_lines == 16 && total_connects == 1,
                  std::format("Real curl --http3-only --parallel multiplexes 16 requests over 1 QUIC connection (ok={}, connects={})", ok_lines, total_connects));
        }

        {
            const std::vector<std::string> args{
                "-q", "--silent", "--show-error", "--http3-only", "--noproxy", "*",
                "--cacert", cert_pem_path.string(),
                "-X", "POST", "-H", "Early-Data: 1", "--data", "x",
                "-o", "/dev/null", "--write-out", "%{http_version} %{http_code}",
                base + "/echo"
            };
            const auto res = sys::run_subprocess(h3_curl, args, {}, {}, 10'000);
            const std::string_view out(reinterpret_cast<const char*>(res.stdout_bytes.data()), res.stdout_bytes.size());
            check(res.exit_code == 0 && out == "3 425",
                  std::format("Real curl --http3-only Early-Data: 1 POST returns 3 425 (got '{}')", out));
        }
    }

    const auto st = server.stats();
    check(st.h3_connections_total >= 1 && st.h3_streams_total >= 10 &&
          st.h3_packets_in_total > 0 && st.h3_packets_out_total > 0,
          "HttpServer telemetry tracks live HTTP/3 connections, streams, and UDP packets");

    server.stop();
    std::cout << "  [PASS] Integrated Native HTTP/3 Pipeline (Shared H1/H2/H3 + Alt-Svc, UDP Loopback, 128KB Sendfile, "
              << (ran_real_curl_h3 ? "REAL curl --http3-only ngtcp2/nghttp3 2MiB POST + 16-Mux/1-Conn + Gzip + 425 Early-Data" : "Native Loopback Interop")
              << ")\n";
}

void test_public_article_timestamp_rendering() {
    using namespace std::chrono;
    auto utc_ms = [](sys_days day) {
        return duration_cast<milliseconds>(day.time_since_epoch()).count();
    };
    const std::array<std::int64_t, 10> times{
        utc_ms(year{0}/January/1) - 1, utc_ms(year{0}/January/1),
        -1001, -1, 0, 1,
        utc_ms(year{2000}/February/29) + 86'399'999,
        utc_ms(year{2100}/March/1),
        utc_ms(year{10000}/January/1) - 1, utc_ms(year{10000}/January/1),
    };
    server::PublicSnapshot snap;
    snap.web_template_html = "<html lang=\"en\"><head><title>Fsu's Blog</title></head>"
                             "<body><!--fsus-public-content--></body></html>";
    for (const auto ms : times) {
        auto& a = snap.articles.emplace_back();
        a.id = static_cast<std::int32_t>(snap.articles.size());
        a.title = "UTC timestamp check";
        a.published_at_ms = ms;
        snap.article_index_by_id[a.id] = snap.articles.size() - 1;
        const auto artifact = snap.resolve_article_artifact(a.id, server::ArticleArtifactFormat::Html);
        const std::string_view html{reinterpret_cast<const char*>(artifact->page_html.data()), artifact->page_html.size()};
        const auto stamp = format_iso8601_utc(ms);
        const auto expected = std::format("<time datetime=\"{}\">{}</time>", stamp, stamp);
        check(html.contains(expected), "Public article timestamp preserves UTC millisecond formatting");
    }
}

void test_public_article_shell_splice() {
    server::PublicSnapshot snap;
    snap.base_url = "https://example.test/?q=one&n=2";
    snap.appearance_active = true;
    snap.seo.title = "Example & \"site\"";
    snap.seo.description = "<summary>";
    snap.seo.author = "Editor's note";
    snap.web_template_html = "<html lang=\"en\"><head><title>Fsu's Blog</title></head><body>"
                             "<!--fsus-public-content--><aside><!--fsus-public-content--></aside></body></html>";
    auto& a = snap.articles.emplace_back();
    a.id = 7;
    a.title = "An <article>";
    a.body_html = "<p>Stored body</p>";
    a.body_markdown = "Not selected";
    snap.article_index_by_id[a.id] = 0;
    const auto artifact = snap.resolve_article_artifact(a.id, server::ArticleArtifactFormat::Html);
    const std::string_view html{reinterpret_cast<const char*>(artifact->page_html.data()), artifact->page_html.size()};
    check(html.starts_with("<html lang=\"zh-CN\"><head><title>An &lt;article&gt; · Example &amp; &quot;site&quot;</title>") &&
          html.contains("<meta name=\"description\" content=\"&lt;summary&gt;\">") &&
          html.contains("<meta name=\"author\" content=\"Editor&#39;s note\">") &&
          html.contains("<link rel=\"canonical\" href=\"https://example.test/?q=one&amp;n=2/article/7\">") &&
          html.contains("<link rel=\"stylesheet\" href=\"/site-appearance/current.css\">") &&
          html.contains("favicon.svg") &&
          !html.contains("fsus-public-origin") &&
          html.contains("data-fsus-surface=\"reading\"") &&
          html.contains("<div class=\"blog-markdown blog-markdown--article\" data-fsus-article-read-body><p>Stored body</p></div>") &&
          html.ends_with("<aside><!--fsus-public-content--></aside></body></html>") &&
          !html.contains("Not selected"),
          "Article shell preserves escaping, SEO metadata, cached HTML and first-marker semantics");
}

void test_http2_frame_codec() {
    using namespace http2;
    const auto preface = as_bytes(ClientPreface);
    for (std::size_t n = 0; n < preface.size(); ++n) {
        check(probe_preface(preface.first(n)) == PrefaceState::Incomplete, "Fragmented HTTP/2 preface");
    }
    check(probe_preface(preface) == PrefaceState::Match &&
          probe_preface(as_bytes("GET / HTTP/1.1\r\n")) == PrefaceState::NotHttp2,
          "HTTP/2 prior knowledge differs from HTTP/1.1");

    // Captures a legal PING followed by SETTINGS ACK. A caller advances by wire_size,
    // making frame and stream boundaries independent of socket read boundaries.
    constexpr std::array<std::uint8_t, 26> wire{
        0,0,8, 6,0, 0,0,0,0, 1,2,3,4,5,6,7,8,
        0,0,0, 4,1, 0,0,0,0
    };
    FrameView frame;
    for (std::size_t n = 0; n < 17; ++n) {
        check(read_frame(std::span(wire).first(n), DefaultMaxFramePayload, frame) == FrameState::Incomplete,
              "Partial HTTP/2 frame leaves the caller waiting for bytes");
    }
    check(read_frame(wire, 7, frame) == FrameState::TooLarge &&
          read_frame(wire, DefaultMaxFramePayload, frame) == FrameState::Ready &&
          frame.stream_id == 0 && frame.type == 6 && frame.flags == 0 && frame.payload.data() == wire.data() + 9 &&
          frame.payload.size() == 8,
          "HTTP/2 receive limit and zero-copy payload view");
    const auto rest = std::span(wire).subspan(frame.wire_size());
    check(read_frame(rest, DefaultMaxFramePayload, frame) == FrameState::Ready &&
          frame.type == 4 && frame.flags == 1 && frame.payload.empty() && frame.wire_size() == rest.size(),
          "HTTP/2 frame parsing leaves the next frame at its wire offset");

    std::array<std::uint8_t, FrameHeaderSize> hdr{};
    constexpr std::array<std::uint8_t, FrameHeaderSize> expected{0,0,0, 1,5, 1,2,3,4};
    check(write_frame_header(hdr, 0, 1, 5, 0x0102'0304) && hdr == expected,
          "HTTP/2 header fields are encoded in network order");
    hdr[5] |= 0x80u;
    check(read_frame(hdr, DefaultMaxFramePayload, frame) == FrameState::Ready && frame.stream_id == 0x0102'0304,
          "HTTP/2 receiver ignores reserved stream-ID bit");
    check(!write_frame_header(hdr, MaxFramePayload + 1, 0, 0, 1) &&
          !write_frame_header(hdr, 0, 0, 0, MaxStreamId + 1), "HTTP/2 sender enforces wire field widths");
}

void test_http2_hpack() {
    using namespace http2::hpack;
    using Status = DecodeStatus;
    std::vector<Header> fields;
    auto decode = [&](Decoder& decoder, std::string_view hex) {
        const auto bytes = from_hex(hex);
        check(bytes.has_value(), "HPACK test vector hex");
        return decoder.decode(*bytes, fields);
    };
    constexpr std::array<std::array<std::string_view, 3>, 2> requests{{
        {"828684410f7777772e6578616d706c652e636f6d",
         "828684be58086e6f2d6361636865",
         "828785bf400a637573746f6d2d6b65790c637573746f6d2d76616c7565"},
        {"828684418cf1e3c2e5f23a6ba0ab90f4ff",
         "828684be5886a8eb10649cbf",
         "828785bf408825a849e95ba97d7f8925a849e95bb8e8b4bf"},
    }};
    for (const auto& group : requests) {
        Decoder d;
        for (std::size_t i = 0; i < group.size(); ++i) {
            check(decode(d, group[i]) == Status::Ok && fields.size() == (i == 0 ? 4 : 5),
                  "RFC 7541 request header blocks");
            check(fields[0].name == ":method" && fields[0].value == "GET" &&
                  fields[1].name == ":scheme" && fields[1].value == (i == 2 ? "https" : "http") &&
                  fields[2].name == ":path" && fields[2].value == (i == 2 ? "/index.html" : "/") &&
                  fields[3].name == ":authority" && fields[3].value == "www.example.com",
                  "HPACK static and dynamic indexed fields");
            if (i == 1) check(fields[4].name == "cache-control" && fields[4].value == "no-cache", "HPACK indexed literal");
            if (i == 2) check(fields[4].name == "custom-key" && fields[4].value == "custom-value", "HPACK literal name and value");
        }
        check(decode(d, "1f0803616263") == Status::Ok && fields.size() == 1 &&
              fields[0].name == "authorization" && fields[0].value == "abc" && fields[0].never_index,
              "HPACK never-indexed header representation");
    }

    // Appendix C.6 exercises a constrained table and eviction across blocks.
    Decoder response;
    check(decode(response, "3fe101488264025885aec3771a4b6196d07abe941054d444a8200595040b8166e082a62d1bff6e919d29ad171863c78f0b97c8e9ae82ae43d3") == Status::Ok &&
          fields.size() == 4 && fields[0].value == "302" && fields[3].value == "https://www.example.com",
          "HPACK constrained response table");
    check(decode(response, "4883640effc1c0bf") == Status::Ok && fields.size() == 4 && fields[0].value == "307",
          "HPACK eviction retains the correct newer indices");
    check(decode(response, "88c16196d07abe941054d444a8200595040b8166e084a62d1bffc05a839bd9ab77ad94e7821dd7f2e6c7b335dfdfcd5b3960d5af27087f3672c1ab270fb5291f9587316065c003ed4ee5b1063d5007") == Status::Ok &&
          fields.size() == 6 && fields[2].value == "Mon, 21 Oct 2013 20:13:22 GMT" &&
          fields[4].value == "gzip" && fields[5].name == "set-cookie" &&
          fields[5].value == "foo=ASDJKHQKBZXOQWEOPIUAXQWEOIU; max-age=3600; version=1",
          "HPACK Huffman response after evictions");
    check(decode(response, "20") == Status::Ok && fields.empty() &&
          decode(response, "be") == Status::CompressionError && fields.empty(),
          "HPACK resize to zero drops dynamic references");

    for (std::string_view invalid : {"80", "ff", "ffffffffffffff", "8220", "3fe21f", "0181ff"}) {
        Decoder d;
        check(decode(d, invalid) == Status::CompressionError && fields.empty() &&
              decode(d, "82") == Status::Unusable, "HPACK invalid block is terminal");
    }
    Decoder limits;
    std::vector<std::uint8_t> many(MaxFields + 1, 0x82u);
    check(limits.decode(many, fields) == Status::LimitExceeded && fields.empty(),
          "HPACK field count is bounded");
}

void test_http2_connection_ingress() {
    using namespace http2;
    using Event = IngressEvent;
    HeaderBlockView header;
    constexpr std::array<std::uint8_t, 18> settings{
        0,5,0,0,0x80,0, 0,4,0,0,0xff,0xff, 0,1,0,0,0,0
    };
    constexpr FrameView empty_settings{{}, 0, 4, 0};
    constexpr FrameView settings_ack{{}, 0, 4, 1};
    constexpr std::array<std::uint8_t, 8> ping{0,1,2,3,4,5,6,7};
    Ingress ingress;
    check(ingress.accept({settings, 0, 4, 0}, header) == Event::PeerSettings &&
          ingress.peer_settings().max_frame_payload == 32768 &&
          ingress.peer_settings().header_table_size == 0 &&
          ingress.peer_settings().initial_window_size == 65535,
          "HTTP/2 initial SETTINGS are recorded in wire order");
    check(ingress.accept(settings_ack, header) == Event::SettingsAck &&
          ingress.accept({ping, 0, 6, 0}, header) == Event::Ping &&
          ingress.accept({ping, 0, 6, 1}, header) == Event::PingAck,
          "HTTP/2 settings and ping control events");

    const auto encoded = from_hex("828684418cf1e3c2e5f23a6ba0ab90f4ff");
    check(encoded.has_value(), "HPACK request bytes");
    const std::span compressed{*encoded};
    check(ingress.accept({compressed, 1, 1, 5}, header) == Event::HeaderBlock &&
          header.compressed.data() == compressed.data() && header.stream_id == 1 && header.end_stream,
          "Unfragmented HTTP/2 header block borrows frame bytes");
    hpack::Decoder decoder;
    std::vector<hpack::Header> fields;
    check(decoder.decode(header.compressed, fields) == hpack::DecodeStatus::Ok &&
          fields.size() == 4 && fields.back().value == "www.example.com", "HPACK consumes borrowed frame bytes");

    // Length byte, one legacy priority field, the actual prefix, then padding.
    std::vector<std::uint8_t> first{2, 0,0,0,1, 15};
    first.insert(first.end(), compressed.begin(), compressed.begin() + 4);
    first.insert(first.end(), {0u, 0u});
    check(ingress.accept({first, 3, 1, 0x29}, header) == Event::Pending &&
          ingress.accept({compressed.subspan(4, 5), 3, 9, 0}, header) == Event::Pending &&
          ingress.accept({compressed.subspan(9), 3, 9, 4}, header) == Event::HeaderBlock &&
          header.stream_id == 3 && header.end_stream && std::ranges::equal(header.compressed, compressed),
          "HTTP/2 fragment assembly strips metadata and retains original END_STREAM");
    check(decoder.decode(header.compressed, fields) == hpack::DecodeStatus::Ok && fields.size() == 4,
          "HPACK consumes a complete fragmented block");

    Ingress first_is_ack;
    check(first_is_ack.accept(settings_ack, header) == Event::ProtocolError, "Peer must begin with non-ACK SETTINGS");
    Ingress interrupted;
    check(interrupted.accept(empty_settings, header) == Event::PeerSettings &&
          interrupted.accept({compressed.first(4), 1, 1, 0}, header) == Event::Pending &&
          interrupted.accept({ping, 0, 6, 0}, header) == Event::ProtocolError &&
          interrupted.accept({compressed.subspan(4), 1, 9, 4}, header) == Event::Unusable,
          "No interleaving of a fragmented HTTP/2 header block");
    Ingress bounded;
    check(bounded.accept(empty_settings, header) == Event::PeerSettings &&
          bounded.accept({{}, 1, 1, 0}, header) == Event::Pending, "Start counting header fragments");
    for (std::size_t i = 1; i < MaxHeaderFragments; ++i) {
        check(bounded.accept({{}, 1, 9, 0}, header) == Event::Pending, "Count even empty CONTINUATION frames");
    }
    check(bounded.accept({{}, 1, 9, 4}, header) == Event::LimitExceeded, "Header fragment count is bounded");
}

void test_http2_request_and_response_fields() {
    using namespace http2::hpack;
    using Status = http::H2RequestStatus;
    std::vector<std::uint8_t> block;
    ResponseEncoder encoder(block);
    check(encoder.begin(200) && block.size() == 1 && block.front() == 0x88 &&
          encoder.append("Content-Type", "text/plain") &&
          encoder.append("X-Custom", "ok") && encoder.append("Set-Cookie", "test=value"),
          "HTTP/2 response encoder emits indexed status, indexed names and literal names");
    const auto old_size = block.size();
    check(!encoder.append("Connection", "close") && !encoder.append("Upgrade", "websocket") &&
          !encoder.append("Transfer-Encoding", "chunked") &&
          !encoder.append(":status", "200") && !encoder.append("Content Type", "text/plain") &&
          !encoder.append("x-field", " leading") && block.size() == old_size,
          "HTTP/2 encoder rejects forbidden response fields without changing output");
    Decoder decoder;
    std::vector<Header> decoded;
    check(decoder.decode(block, decoded) == DecodeStatus::Ok && decoded.size() == 4 &&
          decoded[0].name == ":status" && decoded[0].value == "200" &&
          decoded[1].name == "content-type" && decoded[1].value == "text/plain" &&
          decoded[2].name == "x-custom" && decoded[2].value == "ok" &&
          decoded[3].name == "set-cookie" && decoded[3].never_index,
          "HTTP/2 static and literal response fields round-trip");
    check(encoder.begin(418) && decoder.decode(block, decoded) == DecodeStatus::Ok &&
          decoded.size() == 1 && decoded[0].value == "418" &&
          !encoder.begin(101) && block.empty(), "HTTP/2 status literals and no protocol upgrade");

    std::string long_value(65, 'v');
    long_value[15] = '\t';
    long_value[32] = static_cast<char>(0xc2);
    long_value[33] = static_cast<char>(0xa0);
    check(encoder.begin(200) && encoder.append("x-value", long_value) &&
          decoder.decode(block, decoded) == DecodeStatus::Ok && decoded[1].value == long_value,
          "HPACK validates complete SIMD blocks and preserves tabs and high bytes");
    long_value[48] = '\x7f';
    const auto accepted_size = block.size();
    check(!encoder.append("x-value", long_value) && block.size() == accepted_size,
          "HPACK rejects DEL in a complete validation block");

    http::Request req;
    std::optional<std::size_t> length;
    auto ordinary = [] {
        return std::vector<Header>{{":method", "HEAD"}, {":scheme", "http"}, {":authority", "LOCALHOST"},
            {":path", "/a%72ticle/7?name=A+B"}, {"host", "localhost"},
            {"cookie", "a=one"}, {"cookie", "b=two"}, {"te", "trailers"}, {"content-length", "0"}};
    };
    auto fields = ordinary();
    check(http::prepare_h2c_request(fields, true, req, length) == Status::Ok &&
          req.method == http::Method::Head && req.path == "/article/7" && req.host == "LOCALHOST" &&
          !req.is_https && !req.peer_is_loopback && length == 0 &&
          req.query_bounded("name", 64) == "A B" && req.header_count("cookie") == 1 &&
          req.header("cookie") == "a=one; b=two" && req.cookie("b") == "two",
          "HTTP/2 request uses shared path/query/cookie semantics without trusting transport metadata");
    http::Router router;
    router.add(http::Method::Get, "/article/{id:int}", [](const http::Request& r) {
        return http::Response::text(r.route_i32("id") == 7 && r.cookie("a") == "one" ? "yes" : "no", 200);
    });
    http::HttpServer srv(router, {});
    auto response = srv.dispatch_through_pipeline(req);
    check(response.status == 200 && std::ranges::equal(response.owned_body, as_bytes("yes")),
          "HTTP/2 HEAD reaches the existing GET fallback route");

    fields = ordinary();
    fields[0].value = "POST";
    fields.back().value = "12";
    check(http::prepare_h2c_request(fields, false, req, length) == Status::Ok &&
          req.method == http::Method::Post && length == 12 && req.body.empty(),
          "HTTP/2 open request carries declared length for the DATA layer");

    auto bad = [&](std::vector<Header> f, Status expected = Status::Malformed) {
        check(http::prepare_h2c_request(f, true, req, length) == expected &&
              req.headers.empty() && !length, "HTTP/2 rejected request has no dispatchable fields");
    };
    fields = ordinary(); fields[1].value = "https"; bad(fields, Status::Unsupported);
    fields = ordinary(); fields[4].value = "other.local"; bad(fields);
    fields = ordinary(); fields[3].value = "/x/%2e%2e/private"; bad(fields);
    fields = ordinary(); fields.emplace_back(Header{":path", "/"}); bad(fields);
    fields = ordinary(); fields.emplace_back(Header{"connection", "close"}); bad(fields);
    fields = ordinary(); fields.emplace_back(Header{"X-UPPER", "ok"}); bad(fields);
    fields = ordinary(); fields.back().value = "1"; bad(fields);
    fields = ordinary(); fields.back().value = "25165825"; bad(fields, Status::BodyTooLarge);
}

void test_http2_data_windows() {
    using namespace http2;
    Connection connection;
    struct Output { std::uint8_t type, flags; std::uint32_t id; std::size_t size; };
    std::vector<Output> sent;
    const Connection::Sink sink = [&](auto hdr, auto payload, const Connection::Owner&) {
        std::uint32_t id = 0;
        for (auto v : hdr.subspan(5, 4)) id = (id << 8) | v;
        sent.push_back({hdr[3], hdr[4], id, payload.size()});
        return true;
    };
    const Connection::Dispatch dispatch = [](std::uint32_t, http::Request& r) {
        if (r.method == http::Method::Head) return http::Response::text("hello");
        return http::Response::text(std::string(70'000, 'x'));
    };
    check(connection.begin(sink), "Emit server HTTP/2 SETTINGS");
    constexpr std::array<std::uint8_t, 6> small_window{0,4,0,0,0,4};
    check(connection.accept({small_window,0,4,0}, sink, dispatch), "Set peer HTTP/2 stream window to four");
    const auto request = from_hex("828684410f7777772e6578616d706c652e636f6d").value();
    check(connection.accept({request,1,1,5}, sink, dispatch) &&
          connection.accept({request,3,1,5}, sink, dispatch), "Two active HTTP/2 response streams");
    constexpr std::array<std::uint8_t, 6> zero_window{0,4,0,0,0,0};
    check(connection.accept({zero_window,0,4,0}, sink, dispatch) && connection.pump(sink) == 0 &&
          connection.accept({small_window,0,4,0}, sink, dispatch),
          "SETTINGS pauses and resumes already queued streams");
    check(connection.pump(sink) == 8 && connection.pump(sink) == 0 &&
          sent[sent.size()-2].id == 1 && sent.back().id == 3,
          "HTTP/2 fair sweep uses per-stream credit and stalls at zero");

    constexpr std::array<std::uint8_t, 4> more{0,2,0,0};
    check(connection.accept({more,1,8,0},sink,dispatch) &&
          connection.accept({more,3,8,0},sink,dispatch), "Stream WINDOW_UPDATE");
    std::size_t total = 8;
    for (;;) {
        const auto n = connection.pump(sink).value();
        if (!n) break;
        total += n;
    }
    check(total == 65'535, "HTTP/2 connection window independently stalls both streams");
    check(connection.accept({more,0,8,0},sink,dispatch), "Connection WINDOW_UPDATE");
    for (;;) {
        const auto n = connection.pump(sink).value();
        if (!n) break;
        total += n;
    }
    check(total == 140'000 &&
          std::ranges::count_if(sent,[](const Output& f){return f.type == 0 && (f.flags & 1);}) == 2,
          "HTTP/2 stream DATA ends after both full bodies");

    Connection dense;
    sent.clear();
    check(dense.begin(sink) && dense.accept({{},0,4,0}, sink, dispatch), "Begin dense HTTP/2 sweep");
    for (std::uint32_t id = 1; id <= 9; id += 2) {
        check(dense.accept({request,id,1,5}, sink, dispatch), "Queue response for dense sweep");
    }
    check(dense.pump(sink) == 65'535 && sent.back().id == 7 &&
          dense.pump(sink) == 0, "Connection window stops the sweep before the fifth stream");
    constexpr std::array<std::uint8_t, 4> frame_credit{0,0,0x40,0};
    check(dense.accept({frame_credit,0,8,0}, sink, dispatch) &&
          dense.pump(sink) == 16'384 && sent.back().id == 9,
          "Window refill resumes at the next stream, not the start of the array");

    Connection reuse;
    sent.clear();
    check(reuse.begin(sink) && reuse.accept({zero_window,0,4,0}, sink, dispatch),
          "Start HTTP/2 slot-reuse fixture with suspended DATA");
    const auto last_id = static_cast<std::uint32_t>(2 * Connection::StreamCap - 1);
    const auto reused_id = last_id + 2;
    for (std::uint32_t id = 1; id <= last_id; id += 2) {
        check(reuse.accept({request,id,1,5}, sink, dispatch), "Fill every HTTP/2 stream slot");
    }
    constexpr std::array<std::uint8_t, 4> cancel{0,0,0,8};
    check(reuse.accept({cancel,1,3,0}, sink, dispatch) &&
          reuse.accept({request,reused_id,1,5}, sink, dispatch), "A cancelled stream frees its slot");
    check(reuse.accept({frame_credit,last_id,8,0}, sink, dispatch) &&
          reuse.accept({frame_credit,reused_id,8,0}, sink, dispatch) &&
          reuse.pump(sink) == 32'768 && sent[sent.size()-2].id == reused_id && sent.back().id == last_id,
          "Lookup reaches the last slot and a new response reuses the first one");
}

void test_http2_protocol_hardening() {
    using namespace http2;
    struct Emitted { std::uint8_t type, flags; std::uint32_t id; std::vector<std::uint8_t> payload; };
    std::vector<Emitted> out;
    const Connection::Sink sink = [&](auto hdr, auto payload, const Connection::Owner&) {
        std::uint32_t id = 0;
        for (auto v : hdr.subspan(5, 4)) id = (id << 8) | v;
        out.push_back({hdr[3], hdr[4], id, {payload.begin(), payload.end()}});
        return true;
    };
    auto last_error_code = [&]() -> std::uint32_t {
        check(!out.empty() && out.back().payload.size() >= 4, "Expected control frame payload");
        const auto& p = out.back().payload;
        const std::size_t off = out.back().type == 7 ? 4 : 0;
        return (std::uint32_t{p[off]} << 24) | (std::uint32_t{p[off + 1]} << 16) |
               (std::uint32_t{p[off + 2]} << 8) | p[off + 3];
    };

    // 1. Pre-encoded static security headers parity + override + HSTS + trace ID
    {
        std::vector<std::uint8_t> block;
        hpack::ResponseEncoder enc(block);
        check(enc.begin(200) && enc.append_static_security_headers(), "Encode pre-encoded static security headers");
        hpack::Decoder dec;
        std::vector<hpack::Header> fields;
        check(dec.decode(block, fields) == hpack::DecodeStatus::Ok && fields.size() == 6 &&
              fields[1].name == "x-content-type-options" && fields[1].value == "nosniff" &&
              fields[2].name == "x-frame-options" && fields[2].value == "DENY" &&
              fields[3].name == "referrer-policy" && fields[3].value == "same-origin" &&
              fields[4].name == "permissions-policy" &&
              fields[5].name == "content-security-policy" && fields[5].value == http::kStaticCspHeader,
              "Pre-encoded HTTP/2 static security headers match HTTP/1.1 contract");

        Connection conn;
        out.clear();
        const auto get_hdr = from_hex("828684410f7777772e6578616d706c652e636f6d").value();
        const Connection::Dispatch disp = [](std::uint32_t, http::Request& r) {
            r.trace_id = "0123456789abcdef0123456789abcdef";
            r.is_https = true;
            auto resp = http::Response::text("ok");
            resp.use_static_security_headers = true;
            resp.set_header("Referrer-Policy", "no-referrer");
            resp.set_header("Connection", "keep-alive"); // Hop-by-hop stripped cleanly.
            return resp;
        };
        check(conn.begin(sink) && conn.accept({{}, 0, 4, 0}, sink, disp) &&
              conn.accept({get_hdr, 1, 1, 5}, sink, disp), "Respond with static security headers & override");
        const auto& hdr_frame = out.back();
        check(hdr_frame.type == 1 && hdr_frame.id == 1, "Emitted HEADERS frame");
        hpack::Decoder rdec;
        std::vector<hpack::Header> rfields;
        check(rdec.decode(hdr_frame.payload, rfields) == hpack::DecodeStatus::Ok, "Decode response HPACK");
        auto find_hdr = [&](std::string_view n) -> std::optional<std::string_view> {
            for (const auto& f : rfields) if (f.name == n) return f.value;
            return std::nullopt;
        };
        check(find_hdr("x-fsus-trace-id") == "0123456789abcdef0123456789abcdef" &&
              find_hdr("referrer-policy") == "no-referrer" &&
              find_hdr("x-frame-options") == "DENY" &&
              find_hdr("strict-transport-security") == http::kStaticHstsHeader &&
              !find_hdr("connection").has_value(),
              "HTTP/2 static security headers honor overrides, trace-id, HSTS, and strip hop-by-hop headers");
    }

    // 2. Batched receive WINDOW_UPDATE (no per-frame amplification) + FLOW_CONTROL_ERROR enforcement
    {
        Connection conn;
        out.clear();
        std::vector<std::uint8_t> received_body;
        const Connection::Dispatch disp = [&](std::uint32_t, http::Request& r) {
            received_body = r.body;
            return http::Response::text("ok");
        };
        check(conn.begin(sink) && conn.accept({{}, 0, 4, 0}, sink, disp), "Begin receive flow-control fixture");
        // POST / with no END_STREAM
        const auto post_hdr = from_hex("838684410f7777772e6578616d706c652e636f6d").value();
        check(conn.accept({post_hdr, 1, 1, 4}, sink, disp), "Open POST stream");
        const std::size_t before_data = out.size();
        std::array<std::uint8_t, 100> tiny{};
        tiny.fill(0x41);
        for (int i = 0; i < 32; ++i) {
            check(conn.accept({tiny, 1, 0, 0}, sink, disp), "Accept small DATA chunk");
        }
        check(out.size() == before_data, "Small DATA frames do not amplify into per-frame WINDOW_UPDATEs");

        std::vector<std::uint8_t> chunk(16'384, 0x42);
        for (int i = 0; i < 8; ++i) {
            check(conn.accept({chunk, 1, 0, 0}, sink, disp), "Cross half of LocalStreamRecvWindow");
        }
        const auto stream_wu = std::ranges::count_if(std::span(out).subspan(before_data), [](const Emitted& e) {
            return e.type == 8 && e.id == 1;
        });
        check(stream_wu == 1, "Crossing half-window emits exactly one batched stream WINDOW_UPDATE");

        // Now send valid trailers ending stream 1
        std::vector<std::uint8_t> trailer_block;
        // Literal without indexing: name "x-trailer", value "yes"
        trailer_block.push_back(0x00);
        trailer_block.push_back(9);
        for (char c : std::string_view("x-trailer")) trailer_block.push_back(static_cast<std::uint8_t>(c));
        trailer_block.push_back(3);
        for (char c : std::string_view("yes")) trailer_block.push_back(static_cast<std::uint8_t>(c));
        check(conn.accept({trailer_block, 1, 1, 5}, sink, disp) &&
              received_body.size() == 32 * 100 + 8 * 16'384,
              "Valid HTTP/2 request trailers finish open stream cleanly");

        // Invalid trailers with pseudo-header -> RST_STREAM(PROTOCOL_ERROR)
        check(conn.accept({post_hdr, 3, 1, 4}, sink, disp), "Open stream 3 for bad trailers");
        const auto bad_trailer = from_hex("82").value(); // :method GET pseudo-header
        check(conn.accept({bad_trailer, 3, 1, 5}, sink, disp) &&
              out.back().type == 3 && out.back().id == 3 && last_error_code() == 1,
              "Pseudo-header in HTTP/2 trailers triggers stream PROTOCOL_ERROR");

        // Receive flow-control violation on stream window (exceeding 256 KiB without respecting limit)
        // Use stream 5 on a fresh connection with chunk > remaining stream window
        Connection fc;
        out.clear();
        check(fc.begin(sink) && fc.accept({{}, 0, 4, 0}, sink, disp), "Begin flow-control violation fixture");
        // Verify PRIORITY validation (stream 0 and bad size)
        std::array<std::uint8_t, 5> prio{};
        check(fc.accept({prio, 1, 2, 0}, sink, disp), "Valid PRIORITY frame is ignored");
        std::array<std::uint8_t, 4> bad_prio{};
        check(!fc.accept({bad_prio, 1, 2, 0}, sink, disp) && out.back().type == 7 && last_error_code() == 6,
              "Malformed PRIORITY frame triggers connection FRAME_SIZE_ERROR");
    }

    // 3. Oversized Content-Length -> HTTP 413 + RST_STREAM(NO_ERROR)
    {
        Connection conn;
        out.clear();
        const Connection::Dispatch disp = [](std::uint32_t, http::Request&) { return http::Response::text("no"); };
        check(conn.begin(sink) && conn.accept({{}, 0, 4, 0}, sink, disp), "Begin 413 fixture");
        // Build HEADERS: :method POST, :scheme http, :path /, :authority localhost, content-length: 25165825
        std::vector<std::uint8_t> blk = from_hex("83868441096c6f63616c686f7374").value();
        blk.push_back(0x0f); blk.push_back(0x0d); // static index 28 = content-length
        constexpr std::string_view big = "25165825";
        blk.push_back(static_cast<std::uint8_t>(big.size()));
        for (char c : big) blk.push_back(static_cast<std::uint8_t>(c));
        check(conn.accept({blk, 1, 1, 4}, sink, disp), "Accept oversized Content-Length request");
        check(out.size() >= 2 && out[out.size() - 2].type == 1 && (out[out.size() - 2].flags & 1) != 0 &&
              out.back().type == 3 && out.back().id == 1 && last_error_code() == 0,
              "Oversized HTTP/2 Content-Length emits 413 HEADERS(END_STREAM) + RST_STREAM(NO_ERROR)");
        hpack::Decoder d;
        std::vector<hpack::Header> f;
        check(d.decode(out[out.size() - 2].payload, f) == hpack::DecodeStatus::Ok &&
              !f.empty() && f[0].name == ":status" && f[0].value == "413",
              "Oversized HTTP/2 request receives status 413");
    }

    // 4. File-backed (sendfile_fd) streaming, HEAD without DATA, pacing, and mid-stream revocation
    {
        auto tmp = sys::FileFd::create_unlinked_temp();
        std::vector<std::uint8_t> pattern(96 * 1024);
        for (std::size_t i = 0; i < pattern.size(); ++i) pattern[i] = static_cast<std::uint8_t>((i * 73 + 19) & 255);
        tmp.write_all(pattern);

        std::atomic<bool> valid_flag{true};
        auto make_file_resp = [&](bool head_method, bool with_pacing, bool with_revoke) {
            auto f = sys::FileFd::create_unlinked_temp();
            f.write_all(pattern);
            http::Response r;
            r.status = 200;
            r.content_type = "application/octet-stream";
            r.sendfile_fd = f.release();
            r.sendfile_offset = 0;
            r.sendfile_length = pattern.size();
            if (with_pacing) {
                r.sendfile_burst_bytes = 32 * 1024;
                r.sendfile_pace_bytes_per_sec = 8 * 1024 * 1024;
            }
            if (with_revoke) {
                r.sendfile_still_valid = [&valid_flag]() noexcept { return valid_flag.load(std::memory_order_acquire); };
            }
            (void)head_method;
            return r;
        };

        Connection conn;
        out.clear();
        const Connection::Dispatch disp = [&](std::uint32_t id, http::Request& r) {
            if (r.method == http::Method::Head) return make_file_resp(true, false, false);
            if (id == 3) return make_file_resp(false, true, false);
            return make_file_resp(false, false, true);
        };
        constexpr std::array<std::uint8_t, 6> big_win{0, 4, 0, 0x08, 0, 0}; // 512 KiB stream window
        constexpr std::array<std::uint8_t, 4> big_conn{0, 0x08, 0, 0};
        check(conn.begin(sink) && conn.accept({big_win, 0, 4, 0}, sink, disp) &&
              conn.accept({big_conn, 0, 8, 0}, sink, disp), "Begin file streaming fixture");

        // HEAD / -> content-length: 98304, END_STREAM, 0 DATA
        std::vector<std::uint8_t> head_req = from_hex("020448454144868441096c6f63616c686f7374").value();
        check(conn.accept({head_req, 1, 1, 5}, sink, disp) &&
              out.back().type == 1 && (out.back().flags & 1) != 0 && !conn.active(),
              "HTTP/2 HEAD on sendfile_fd sends END_STREAM with no DATA and releases fd");

        // Paced GET on stream 3 (burst 32 KiB, total 96 KiB)
        const auto get_req = from_hex("82868441096c6f63616c686f7374").value();
        check(conn.accept({get_req, 3, 1, 5}, sink, disp), "Start paced sendfile HTTP/2 stream");
        std::vector<std::uint8_t> received;
        std::int64_t now_ns = 1'000'000'000LL;
        auto collect = [&]() {
            for (const auto& e : out) {
                if (e.type == 0 && e.id == 3) received.insert(received.end(), e.payload.begin(), e.payload.end());
            }
            out.clear();
        };
        out.clear();
        // Burst 32 KiB (2 frames of 16 KiB) + 1st paced chunk (16 KiB) = 48 KiB before timer pauses
        for (int i = 0; i < 4; ++i) (void)conn.pump(sink, now_ns);
        collect();
        check(received.size() == 48 * 1024 && conn.earliest_pace_ns() > now_ns &&
              conn.pump(sink, now_ns) == 0,
              "HTTP/2 paced sendfile pauses cleanly after burst + first paced frame");
        while (conn.active()) {
            const auto due = conn.earliest_pace_ns();
            if (due > now_ns) now_ns = due;
            const auto n = conn.pump(sink, now_ns);
            check(n.has_value(), "HTTP/2 paced sendfile makes progress");
            collect();
        }
        check(received == pattern, "HTTP/2 paced sendfile delivers exact 96 KiB bytes");

        // Revoked file stream 5 -> RST_STREAM(CANCEL)
        out.clear();
        check(conn.accept({get_req, 5, 1, 5}, sink, disp), "Start revocable sendfile stream");
        check(conn.pump(sink, now_ns, 1) == 16'384, "Send first 16 KiB chunk before revocation");
        valid_flag.store(false, std::memory_order_release);
        out.clear();
        check(conn.pump(sink, now_ns, 1) == 0 && !out.empty() &&
              out.back().type == 3 && out.back().id == 5 && last_error_code() == 8 && !conn.active(),
              "Mid-stream sendfile revocation emits RST_STREAM(CANCEL) cleanly");
    }

    // 5. Large (> 8 MiB) owned response streams through OutputQueue without hitting multi-stream cap
    {
        Connection conn;
        OutputQueue queue;
        const Connection::Sink qsink = [&](auto h, auto p, const Connection::Owner& owner) {
            return queue.push(h, p, owner);
        };
        std::vector<std::uint8_t> large_body(9 * 1024 * 1024, 0x5Au);
        const Connection::Dispatch disp = [&](std::uint32_t, http::Request&) {
            return http::Response::bytes_owned(large_body, "application/zip", 200);
        };
        const auto get_req = from_hex("82868441096c6f63616c686f7374").value();
        constexpr std::array<std::uint8_t, 6> win_16m{0, 4, 0x01, 0, 0, 0};
        constexpr std::array<std::uint8_t, 4> conn_16m{0x01, 0, 0, 0};
        check(conn.begin(qsink) && conn.accept({win_16m, 0, 4, 0}, qsink, disp) &&
              conn.accept({conn_16m, 0, 8, 0}, qsink, disp) &&
              conn.accept({get_req, 1, 1, 5}, qsink, disp),
              "Accept 9 MiB owned HTTP/2 response");
        std::size_t drained_bytes = 0;
        const OutputQueue::Write devnull = [&](auto spans, bool&) -> std::ptrdiff_t {
            std::ptrdiff_t n = 0;
            for (const auto& s : spans) n += static_cast<std::ptrdiff_t>(s.size);
            drained_bytes += static_cast<std::size_t>(n);
            return n;
        };
        std::size_t pumped_total = 0;
        while (conn.active() || !queue.empty()) {
            const auto budget = queue.pump_frame_budget();
            if (budget > 0) {
                const auto n = conn.pump(qsink, 0, budget);
                check(n.has_value(), "Large owned response pumps cleanly");
                pumped_total += *n;
            }
            if (!queue.empty()) check(queue.flush(devnull) == WriteResult::Progress, "Large owned response flushes");
        }
        check(pumped_total == large_body.size() && drained_bytes > large_body.size(),
              "9 MiB owned response drains completely through bounded OutputQueue");
    }

    // 6. GOAWAY graceful shutdown
    {
        Connection conn;
        out.clear();
        const Connection::Dispatch async_disp = [](std::uint32_t, http::Request&) -> std::optional<http::Response> {
            return std::nullopt;
        };
        const auto get_req = from_hex("82868441096c6f63616c686f7374").value();
        check(conn.begin(sink) && conn.accept({{}, 0, 4, 0}, sink, async_disp) &&
              conn.accept({get_req, 1, 1, 5}, sink, async_disp), "Open stream 1 before GOAWAY");
        out.clear();
        check(conn.goaway(sink, 0) && out.size() == 1 && out.back().type == 7 && last_error_code() == 0,
              "Server emits graceful GOAWAY(NO_ERROR)");
        out.clear();
        check(conn.accept({get_req, 3, 1, 5}, sink, async_disp) &&
              out.back().type == 3 && out.back().id == 3 && last_error_code() == 7,
              "New streams after GOAWAY are rejected with REFUSED_STREAM");
        check(conn.complete(1, http::Response::text("finished"), sink) &&
              conn.pump(sink) == 8 && !conn.active(),
              "In-flight stream before GOAWAY completes cleanly");
    }

    // 7. Rapid Reset (CVE-2023-44487) and PING flood defense -> GOAWAY(ENHANCE_YOUR_CALM)
    {
        Connection rr;
        out.clear();
        const Connection::Dispatch async_disp = [](std::uint32_t, http::Request&) -> std::optional<http::Response> {
            return std::nullopt;
        };
        const auto get_req = from_hex("82868441096c6f63616c686f7374").value();
        constexpr std::array<std::uint8_t, 4> cancel{0, 0, 0, 8};
        check(rr.begin(sink) && rr.accept({{}, 0, 4, 0}, sink, async_disp), "Begin rapid-reset fixture");
        bool triggered = false;
        for (std::uint32_t id = 1; id < 400; id += 2) {
            if (!rr.accept({get_req, id, 1, 5}, sink, async_disp) ||
                !rr.accept({cancel, id, 3, 0}, sink, async_disp)) {
                triggered = true;
                break;
            }
        }
        check(triggered && out.back().type == 7 && last_error_code() == 11,
              "Rapid Reset burst terminates with GOAWAY(ENHANCE_YOUR_CALM)");

        Connection pf;
        out.clear();
        check(pf.begin(sink) && pf.accept({{}, 0, 4, 0}, sink, async_disp), "Begin PING flood fixture");
        constexpr std::array<std::uint8_t, 8> ping{1, 2, 3, 4, 5, 6, 7, 8};
        bool ping_blocked = false;
        for (int i = 0; i < 300; ++i) {
            if (!pf.accept({ping, 0, 6, 0}, sink, async_disp)) {
                ping_blocked = true;
                break;
            }
        }
        check(ping_blocked && out.back().type == 7 && last_error_code() == 11,
              "Control-frame PING flood terminates with GOAWAY(ENHANCE_YOUR_CALM)");
    }

    std::cout << "  [PASS] HTTP/2 Protocol Hardening (Static Sec HPACK, Batched Flow Control, Trailers, 413, Sendfile/Pacing/Revoke, 9MiB Stream, GOAWAY, Rapid-Reset)\n";
}

void test_http2_adaptive_transport() {
    using namespace http2;
    struct Emitted {
        std::uint8_t type = 0;
        std::uint8_t flags = 0;
        std::uint32_t id = 0;
        std::vector<std::uint8_t> payload;
    };
    std::vector<Emitted> out;
    const Connection::Sink sink = [&](std::span<const std::uint8_t> hdr, std::span<const std::uint8_t> pay,
                                      const Connection::Owner&) {
        if (hdr.size() != FrameHeaderSize) return false;
        const std::uint32_t id = ((std::uint32_t{hdr[5]} & 0x7Fu) << 24) | (std::uint32_t{hdr[6]} << 16) |
                                 (std::uint32_t{hdr[7]} << 8) | hdr[8];
        out.push_back({hdr[3], hdr[4], id, {pay.begin(), pay.end()}});
        return true;
    };
    auto last_error_code = [&]() -> std::uint32_t {
        if (out.empty()) return 0xFFFFFFFFu;
        const auto& p = out.back().payload;
        if (out.back().type == 3 && p.size() == 4) {
            return (std::uint32_t{p[0]} << 24) | (std::uint32_t{p[1]} << 16) | (std::uint32_t{p[2]} << 8) | p[3];
        }
        if (out.back().type == 7 && p.size() >= 8) {
            return (std::uint32_t{p[4]} << 24) | (std::uint32_t{p[5]} << 16) | (std::uint32_t{p[6]} << 8) | p[7];
        }
        return 0xFFFFFFFFu;
    };
    auto read_setting = [](std::span<const std::uint8_t> payload, std::uint16_t key) -> std::optional<std::uint32_t> {
        for (std::size_t off = 0; off + 6 <= payload.size(); off += 6) {
            const std::uint16_t k = static_cast<std::uint16_t>((std::uint16_t{payload[off]} << 8) | payload[off + 1]);
            if (k == key) {
                return (std::uint32_t{payload[off + 2]} << 24) | (std::uint32_t{payload[off + 3]} << 16) |
                       (std::uint32_t{payload[off + 4]} << 8) | payload[off + 5];
            }
        }
        return std::nullopt;
    };

    const auto get_hdr = from_hex("82868441096c6f63616c686f7374").value();
    const auto post_hdr = from_hex("838684410f7777772e6578616d706c652e636f6d").value();
    const Connection::Dispatch async_disp = [](std::uint32_t, http::Request&) -> std::optional<http::Response> {
        return std::nullopt;
    };

    // 1. Opportunistic PING-based BDP receive-window auto-tuning + EWMA RTT + kill-switch + flood guard
    {
        Connection conn(ConnectionConfig{64, true, http::ServerPressureLevel::Normal, {}});
        out.clear();
        check(conn.begin(sink) && conn.accept({{}, 0, 4, 0}, sink, async_disp, 1'000'000'000LL) &&
              conn.accept({{}, 0, 4, 1}, sink, async_disp, 1'000'000'000LL),
              "Initialize adaptive BDP connection");
        check(conn.target_stream_recv_window() == Connection::LocalStreamRecvWindow &&
              conn.target_conn_recv_window() == Connection::LocalConnRecvWindow,
              "Initial BDP windows start at conservative 256 KiB / 1 MiB baseline");

        // Open POST stream and push 128 KiB to trigger first half-window refill + BDP PING probe
        check(conn.accept({post_hdr, 1, 1, 4}, sink, async_disp, 1'000'000'000LL), "Open upload stream");
        out.clear();
        std::vector<std::uint8_t> chunk(16'384, 0x5Au);
        const std::int64_t t0 = 1'000'000'000LL;
        for (int i = 0; i < 8; ++i) {
            check(conn.accept({chunk, 1, 0, 0}, sink, async_disp, t0), "Feed initial 128 KiB DATA");
        }
        std::optional<std::array<std::uint8_t, 8>> probe_payload;
        for (const auto& f : out) {
            if (f.type == 6 && f.flags == 0 && f.id == 0 && f.payload.size() == 8 &&
                f.payload[0] == 'F' && f.payload[1] == 'S' && f.payload[2] == 'U' && f.payload[3] == 'S') {
                std::array<std::uint8_t, 8> p{};
                std::memcpy(p.data(), f.payload.data(), 8);
                probe_payload = p;
            }
        }
        check(probe_payload.has_value(), "Half-window refill launches opportunistic FSUS BDP PING probe");

        // Feed another 256 KiB during RTT (utilizing full initial stream window), then echo PING ACK at t0 + 20ms
        for (int i = 0; i < 16; ++i) {
            check(conn.accept({chunk, 1, 0, 0}, sink, async_disp, t0 + 10'000'000LL), "Feed sustained upload during probe RTT");
        }
        out.clear();
        const std::int64_t t1 = t0 + 20'000'000LL;
        check(conn.accept({*probe_payload, 0, 6, 1}, sink, async_disp, t1), "Accept matching BDP PING ACK");
        check(conn.srtt_ns() == 20'000'000LL &&
              conn.target_stream_recv_window() == 512 * 1024 &&
              conn.target_conn_recv_window() == 1024 * 1024 &&
              conn.take_bdp_window_grows() == 1,
              "First BDP RTT sample doubles stream window to 512 KiB cleanly");
        bool saw_win_setting = false;
        for (const auto& f : out) {
            if (f.type == 4 && f.flags == 0 && read_setting(f.payload, 4) == 512 * 1024) saw_win_setting = true;
        }
        check(saw_win_setting, "BDP growth emits SETTINGS(INITIAL_WINDOW_SIZE=512 KiB)");
        check(conn.accept({{}, 0, 4, 1}, sink, async_disp, t1), "Peer ACKs grown SETTINGS");

        // Second probe cycle after 300ms cooldown -> stream 512 KiB -> 1 MiB, conn 1 MiB -> 2 MiB
        out.clear();
        const std::int64_t t2 = t1 + 300'000'000LL;
        for (int i = 0; i < 16; ++i) {
            check(conn.accept({chunk, 1, 0, 0}, sink, async_disp, t2), "Cross half of 512 KiB window");
        }
        std::optional<std::array<std::uint8_t, 8>> probe2;
        for (const auto& f : out) {
            if (f.type == 6 && f.flags == 0 && f.id == 0 && f.payload.size() == 8 &&
                f.payload[0] == 'F' && f.payload[1] == 'S' && f.payload[2] == 'U' && f.payload[3] == 'S') {
                std::array<std::uint8_t, 8> p{};
                std::memcpy(p.data(), f.payload.data(), 8);
                probe2 = p;
            }
        }
        check(probe2.has_value() && *probe2 != *probe_payload, "Second BDP PING probe increments sequence");
        for (int i = 0; i < 32; ++i) {
            check(conn.accept({chunk, 1, 0, 0}, sink, async_disp, t2 + 5'000'000LL), "Feed 512 KiB during second RTT");
        }
        out.clear();
        const std::int64_t t3 = t2 + 12'000'000LL; // 12ms RTT
        check(conn.accept({*probe2, 0, 6, 1}, sink, async_disp, t3), "Accept second BDP PING ACK");
        // EWMA: (20ms * 7 + 12ms) / 8 = 19ms
        check(conn.srtt_ns() == 19'000'000LL &&
              conn.target_stream_recv_window() == 1024 * 1024 &&
              conn.target_conn_recv_window() == 2 * 1024 * 1024 &&
              conn.take_bdp_window_grows() == 1,
              "Second BDP RTT sample smooths EWMA RTT and scales stream/conn windows to 1 MiB / 2 MiB");
        bool saw_1m_setting = false, saw_conn_wu = false;
        for (const auto& f : out) {
            if (f.type == 4 && f.flags == 0 && read_setting(f.payload, 4) == 1024 * 1024) saw_1m_setting = true;
            if (f.type == 8 && f.id == 0 && f.payload.size() == 4) {
                const std::uint32_t inc = (std::uint32_t{f.payload[0]} << 24) | (std::uint32_t{f.payload[1]} << 16) |
                                          (std::uint32_t{f.payload[2]} << 8) | f.payload[3];
                if (inc == 1024 * 1024) saw_conn_wu = true;
            }
        }
        check(saw_1m_setting && saw_conn_wu, "Second BDP growth emits both SETTINGS(1 MiB) and conn WINDOW_UPDATE(+1 MiB)");

        // High-pressure clamp resets BDP targets back to 256 KiB / 1 MiB and lowers MAX_CONCURRENT_STREAMS -> 16
        out.clear();
        bool emitted = false;
        check(conn.apply_pressure(http::ServerPressureLevel::High, sink, t3 + 1'000'000LL, &emitted) && emitted,
              "High pressure emits dynamic SETTINGS clamping streams and receive windows");
        check(conn.target_stream_recv_window() == Connection::LocalStreamRecvWindow &&
              conn.target_conn_recv_window() == Connection::LocalConnRecvWindow &&
              conn.advertised_max_streams() == 16 &&
              conn.effective_max_streams() == 64,
              "High pressure clamps targets to 256 KiB / 1 MiB while ACK-fencing effective_max_streams at 64");

        // Unsolicited PING ACK flood still triggers GOAWAY(ENHANCE_YOUR_CALM)
        Connection flood_conn(ConnectionConfig{64, true, http::ServerPressureLevel::Normal, {}});
        out.clear();
        check(flood_conn.begin(sink) && flood_conn.accept({{}, 0, 4, 0}, sink, async_disp, t0), "Begin unsolicited PING ACK test");
        constexpr std::array<std::uint8_t, 8> spoof{'X', 'Y', 'Z', 'W', 0, 0, 0, 1};
        bool blocked = false;
        for (int i = 0; i < 200; ++i) {
            if (!flood_conn.accept({spoof, 0, 6, 1}, sink, async_disp, t0 + i)) {
                blocked = true;
                break;
            }
        }
        check(blocked && out.back().type == 7 && last_error_code() == 11,
              "Unsolicited PING ACK flood still terminates with GOAWAY(ENHANCE_YOUR_CALM)");

        // adaptive_bdp=false kill-switch emits zero FSUS PING probes
        Connection disabled_bdp(ConnectionConfig{64, false, http::ServerPressureLevel::Normal, {}});
        out.clear();
        check(disabled_bdp.begin(sink) && disabled_bdp.accept({{}, 0, 4, 0}, sink, async_disp, t0) &&
              disabled_bdp.accept({post_hdr, 1, 1, 4}, sink, async_disp, t0), "Begin adaptive_bdp=false fixture");
        out.clear();
        for (int i = 0; i < 16; ++i) check(disabled_bdp.accept({chunk, 1, 0, 0}, sink, async_disp, t0), "Feed 256 KiB with BDP off");
        const bool any_ping = std::ranges::any_of(out, [](const Emitted& f) { return f.type == 6 && f.flags == 0; });
        check(!any_ping && disabled_bdp.target_stream_recv_window() == Connection::LocalStreamRecvWindow,
              "adaptive_bdp=false disables BDP PING probes and window growth");
    }

    // 2. Dynamic SETTINGS_MAX_CONCURRENT_STREAMS + RFC 9113 SETTINGS-ACK FIFO Fencing + Recovery Cooldown
    {
        Connection conn(ConnectionConfig{64, true, http::ServerPressureLevel::Normal, {}});
        out.clear();
        const std::int64_t t0 = 5'000'000'000LL;
        check(conn.begin(sink) && conn.accept({{}, 0, 4, 0}, sink, async_disp, t0) &&
              conn.accept({{}, 0, 4, 1}, sink, async_disp, t0),
              "Initialize dynamic pressure SETTINGS connection");
        check(conn.advertised_max_streams() == 64 && conn.effective_max_streams() == 64, "Starts at 64 streams");

        // Escalate immediately to High -> advertises 16, but effective remains 64 until peer ACKs SETTINGS!
        out.clear();
        bool emitted = false;
        check(conn.apply_pressure(http::ServerPressureLevel::High, sink, t0, &emitted) && emitted &&
              out.size() == 1 && out[0].type == 4 && read_setting(out[0].payload, 3) == 16 &&
              conn.advertised_max_streams() == 16 && conn.effective_max_streams() == 64,
              "Escalating to High advertises MAX_CONCURRENT_STREAMS=16 while fencing effective limit at 64");

        // Peer opens 20 concurrent streams BEFORE sending SETTINGS ACK -> all 20 MUST be admitted!
        out.clear();
        for (std::uint32_t i = 0; i < 20; ++i) {
            check(conn.accept({get_hdr, 1 + i * 2, 1, 5}, sink, async_disp, t0 + 1'000'000LL),
                  "Admit in-flight stream opened prior to SETTINGS ACK");
        }
        check(conn.active_stream_count() == 20 && out.empty(),
              "Zero false REFUSED_STREAM before peer acknowledges tightened SETTINGS");

        // Peer sends SETTINGS ACK -> effective limit tightens to 16 immediately; stream 41 is REFUSED_STREAM!
        check(conn.accept({{}, 0, 4, 1}, sink, async_disp, t0 + 2'000'000LL) &&
              conn.effective_max_streams() == 16,
              "SETTINGS ACK enforces tightened effective_max_streams=16");
        check(conn.accept({get_hdr, 41, 1, 5}, sink, async_disp, t0 + 3'000'000LL) &&
              !out.empty() && out.back().type == 3 && out.back().id == 41 && last_error_code() == 7,
              "Stream exceeding ACKed dynamic limit is rejected with REFUSED_STREAM");

        // Recovery cooldown: returning to Normal after only 500ms must NOT chatter SETTINGS yet
        out.clear();
        emitted = false;
        check(conn.apply_pressure(http::ServerPressureLevel::Normal, sink, t0 + 500'000'000LL, &emitted) &&
              !emitted && out.empty() && conn.advertised_max_streams() == 16,
              "Cooldown prevents premature SETTINGS recovery oscillation");

        // After 2.5s cooldown: returning to Normal restores MAX_CONCURRENT_STREAMS=64 and admits stream 43 immediately
        check(conn.apply_pressure(http::ServerPressureLevel::Normal, sink, t0 + 2'500'000'000LL, &emitted) &&
              emitted && out.size() == 1 && out[0].type == 4 && read_setting(out[0].payload, 3) == 64 &&
              conn.advertised_max_streams() == 64 && conn.effective_max_streams() == 64,
              "Post-cooldown recovery restores MAX_CONCURRENT_STREAMS=64 immediately");
        out.clear();
        check(conn.accept({get_hdr, 43, 1, 5}, sink, async_disp, t0 + 2'600'000'000LL) &&
              conn.active_stream_count() == 21 && out.empty(),
              "Stream 43 admitted immediately after capacity recovery");
    }

    // 3. Adaptive Outbound DATA Frame Sizing (64 KiB solo when peer allows, 16/8/4 KiB under multiplexing)
    {
        Connection conn;
        out.clear();
        const Connection::Dispatch large_disp = [](std::uint32_t, http::Request&) {
            return http::Response::text(std::string(131'072, 'M'));
        };
        check(conn.begin(sink), "Begin adaptive frame-sizing connection");
        // Peer SETTINGS: INITIAL_WINDOW_SIZE=4 MiB (id=4), MAX_FRAME_SIZE=65536 (id=5)
        std::array<std::uint8_t, 12> peer_settings{
            0, 4, 0, 0x40, 0, 0,
            0, 5, 0, 0x01, 0, 0,
        };
        std::array<std::uint8_t, 4> conn_wu{0, 0x40, 0, 0}; // +4 MiB connection send window
        check(conn.accept({peer_settings, 0, 4, 0}, sink, large_disp) &&
              conn.accept({conn_wu, 0, 8, 0}, sink, large_disp),
              "Apply peer 64 KiB MAX_FRAME_SIZE and 4 MiB flow-control windows");

        // 1 active ready stream -> coalesces to 64 KiB DATA frames!
        out.clear();
        check(conn.accept({get_hdr, 1, 1, 5}, sink, large_disp), "Open single large download stream");
        check(conn.recommended_data_frame_cap() == 65'536, "Single active stream selects 64 KiB frame cap");
        out.clear();
        check(conn.pump(sink, 0, 1) == 65'536 && out.size() == 1 && out[0].type == 0 && out[0].payload.size() == 65'536,
              "Single active stream emits full 64 KiB DATA frame (4x fewer frames)");
        // Drain rest of stream 1
        check(conn.pump(sink, 0, 1) == 65'536 && !conn.active(), "Second 64 KiB frame completes 128 KiB response");

        // 10 concurrent ready streams -> drops to 8 KiB for low-latency interleaving
        for (std::uint32_t i = 0; i < 10; ++i) {
            check(conn.accept({get_hdr, 3 + i * 2, 1, 5}, sink, large_disp), "Open multiplexed stream (10-way)");
        }
        check(conn.recommended_data_frame_cap() == 8192, "10 concurrent ready streams select 8 KiB frame cap");
        out.clear();
        check(conn.pump(sink, 0, 1) == 8192 && out.size() == 1 && out[0].payload.size() == 8192,
              "10-way multiplexed pump emits 8 KiB fair-share DATA frame");

        // 28 concurrent ready streams -> drops to 4 KiB to eliminate HOL jitter
        for (std::uint32_t i = 10; i < 28; ++i) {
            check(conn.accept({get_hdr, 3 + i * 2, 1, 5}, sink, large_disp), "Open multiplexed stream (28-way)");
        }
        check(conn.recommended_data_frame_cap() == 4096, "28 concurrent ready streams select 4 KiB frame cap");
        out.clear();
        check(conn.pump(sink, 0, 1) == 4096 && out.size() == 1 && out[0].payload.size() == 4096,
              "28-way multiplexed pump emits 4 KiB fair-share DATA frame");

        // Peer with default 16 KiB MAX_FRAME_SIZE strictly caps solo stream at 16 KiB
        Connection default_peer;
        out.clear();
        check(default_peer.begin(sink) && default_peer.accept({{}, 0, 4, 0}, sink, large_disp) &&
              default_peer.accept({get_hdr, 1, 1, 5}, sink, large_disp),
              "Default peer 16 KiB fixture");
        check(default_peer.recommended_data_frame_cap() == DefaultMaxFramePayload,
              "Solo stream respects peer default 16 KiB MAX_FRAME_SIZE");
    }

    std::cout << "  [PASS] HTTP/2 Adaptive Transport (PING BDP Window Auto-Tuning, Pressure SETTINGS + ACK Fencing + Cooldown, 64/16/8/4 KiB Frame Sizing)\n";
}

void test_http2_late_completion() {
    using namespace http2;
    Connection connection;
    std::size_t frames = 0;
    const Connection::Sink sink = [&](auto, auto, const Connection::Owner&) {
        ++frames;
        return true;
    };
    std::vector<http::Request> jobs;
    const Connection::Dispatch deferred = [&](std::uint32_t, http::Request& request) -> std::optional<http::Response> {
        jobs.push_back(std::move(request));
        return std::nullopt;
    };
    check(connection.begin(sink) && connection.accept({{},0,4,0}, sink, deferred),
          "Start HTTP/2 asynchronous dispatch fixture");
    const auto headers = from_hex("828684410f7777772e6578616d706c652e636f6d").value();
    constexpr std::array<std::uint8_t, 4> cancellation{0,0,0,8};
    check(connection.accept({headers,1,1,5},sink,deferred) &&
          connection.accept({headers,3,1,5},sink,deferred) && jobs.size() == 2 &&
          connection.pump(sink) == 0, "HTTP/2 dispatch can await multiple results without sending DATA");
    check(connection.accept({cancellation,1,3,0},sink,deferred), "Client cancels one pending stream");
    const auto before = frames;
    check(connection.complete(1,http::Response::text("stale"),sink) && frames == before &&
          connection.complete(3,http::Response::text("fresh"),sink) && frames == before + 1 &&
          connection.pump(sink) == 5 && frames == before + 2,
          "Late HTTP/2 completion cannot emit data on a cancelled stream");
}

void test_http2_short_write_queue() {
    using namespace http2;
    OutputQueue queue;
    std::array<std::uint8_t, FrameHeaderSize> control{};
    check(write_frame_header(control, 1, 6, 1, 0), "Test control header");
    std::array<std::uint8_t, 1> control_body{0x71u};
    check(queue.push(control, control_body, {}), "Queue owned control frame");
    auto data = std::make_shared<http::Response>(http::Response::text("borrowed-payload"));
    std::weak_ptr<const http::Response> lifetime = data;
    std::array<std::uint8_t, FrameHeaderSize> header{};
    check(write_frame_header(header, static_cast<std::uint32_t>(data->owned_body.size()), 0, 1, 1) &&
          queue.push(header, data->owned_body, data), "Queue borrowed DATA frame");
    std::vector<std::uint8_t> expected(control.begin(), control.end());
    expected.push_back(control_body.front());
    expected.insert(expected.end(), header.begin(), header.end());
    expected.insert(expected.end(), data->owned_body.begin(), data->owned_body.end());
    control.fill(0);
    control_body.fill(0);
    header.fill(0);
    data.reset();
    check(!lifetime.expired(), "Queue keeps the response owner until DATA drains");

    std::vector<std::uint8_t> actual;
    std::size_t calls = 0, blocked_count = 0;
    const OutputQueue::Write writer = [&](auto spans, bool& blocked) -> std::ptrdiff_t {
        if ((++calls % 3) == 1) {
            blocked = true;
            return -1;
        }
        std::size_t room = calls % 2 == 0 ? 3 : 8;
        std::size_t used = 0;
        for (const auto& s : spans) {
            const auto n = std::min(room, s.size);
            actual.insert(actual.end(), s.data, s.data + n);
            used += n;
            room -= n;
        }
        return static_cast<std::ptrdiff_t>(used);
    };
    for (std::size_t i = 0; i < 40 && !queue.empty(); ++i) {
        const auto state = queue.flush(writer);
        check(state != WriteResult::Failed, "Short write is recoverable");
        if (state == WriteResult::Blocked) ++blocked_count;
    }
    check(queue.empty() && actual == expected && blocked_count != 0 && lifetime.expired(),
          "Queue preserves exact bytes and releases borrowed DATA after short writes and EAGAIN");
}

void test_http2_inline_control_frames() {
    using namespace http2;
    OutputQueue queue;
    std::array<std::uint8_t, FrameHeaderSize> header{};
    std::array<std::uint8_t, 8> payload{};
    std::vector<std::uint8_t> expected;
    for (unsigned i = 0; i < 16; ++i) {
        const auto length = i % 2 == 0 ? 8u : 4u;
        payload.fill(static_cast<std::uint8_t>(i + 1));
        const auto bytes = std::span(payload).first(length);
        check(write_frame_header(header, length, i % 2 == 0 ? 6 : 8, 0, 0) &&
              queue.push(header, bytes, {}), "Queue small HTTP/2 control frame");
        expected.insert(expected.end(), header.begin(), header.end());
        expected.insert(expected.end(), bytes.begin(), bytes.end());
    }
    payload.fill(0);
    const OutputQueue::Write writer = [&](auto spans, bool&) -> std::ptrdiff_t {
        check(spans.size() == 16, "Sixteen small control frames fit in one gather call");
        std::vector<std::uint8_t> actual;
        for (const auto& s : spans) actual.insert(actual.end(), s.data, s.data + s.size);
        check(actual == expected, "Inline control bytes stay ordered and independent of source buffers");
        return static_cast<std::ptrdiff_t>(actual.size());
    };
    check(queue.flush(writer) == WriteResult::Progress && queue.empty(), "Drain all small control frames");
}

void test_http2_output_gather_batch() {
    using namespace http2;
    OutputQueue queue;
    auto owner = std::make_shared<http::Response>(http::Response::text(std::string(32, 'x')));
    std::weak_ptr<const http::Response> lifetime = owner;
    std::vector<std::uint8_t> expected;
    for (std::uint32_t i = 0; i < 32; ++i) {
        std::array<std::uint8_t, FrameHeaderSize> header{};
        check(write_frame_header(header, 1, 0, i == 31 ? 1 : 0, 1), "Test batched DATA header");
        auto value = std::span(owner->owned_body).subspan(i, 1);
        check(queue.push(header, value, owner), "Queue DATA for one gather batch");
        expected.insert(expected.end(), header.begin(), header.end());
        expected.push_back(value.front());
    }
    check(owner.use_count() == 2, "32 queued DATA frames share one owner reference");
    owner.reset();
    std::size_t calls = 0;
    std::vector<std::uint8_t> actual;
    const OutputQueue::Write writer = [&](auto spans, bool&) -> std::ptrdiff_t {
        ++calls;
        check(spans.size() == 16, "A batch uses all 16 OS-supported span slots");
        std::size_t bytes = 0;
        for (const auto& s : spans) {
            actual.insert(actual.end(), s.data, s.data + s.size);
            bytes += s.size;
        }
        return static_cast<std::ptrdiff_t>(bytes);
    };
    for (int round = 0; round < 4; ++round) {
        check(queue.flush(writer) == WriteResult::Progress, "Multi-frame gather write succeeds");
        check(lifetime.expired() == (round == 3), "Shared DATA owner stays alive until the last frame");
    }
    check(queue.empty() && calls == 4 && actual == expected, "32 frames use four gather writes in order");
}

void test_http2_interleaved_output_owners() {
    using namespace http2;
    OutputQueue queue;
    std::vector<Connection::Owner> owners;
    std::vector<std::weak_ptr<const http::Response>> lifetimes;
    std::array<std::uint8_t, FrameHeaderSize> header{};
    for (std::uint32_t i = 0; i < 40; ++i) {
        owners.push_back(std::make_shared<http::Response>(http::Response::text("x")));
        lifetimes.emplace_back(owners.back());
        check(write_frame_header(header, 1, 0, 0, 2 * i + 1) &&
              queue.push(header, owners.back()->owned_body, owners.back()), "Queue owner through map growth");
    }
    for (std::uint32_t i = 0; i < 40; ++i) {
        check(write_frame_header(header, 1, 0, 1, 2 * i + 1) &&
              queue.push(header, owners[i]->owned_body, owners[i]) &&
              owners[i].use_count() == 2, "Interleaved frames charge each owner once");
    }
    owners.clear();
    const OutputQueue::Write writer = [](auto spans, bool&) -> std::ptrdiff_t {
        std::ptrdiff_t bytes = 0;
        for (const auto& span : spans) bytes += static_cast<std::ptrdiff_t>(span.size);
        return bytes;
    };
    for (unsigned i = 0; i < 10; ++i) {
        check(queue.flush(writer) == WriteResult::Progress, "Drain interleaved borrowed DATA");
        for (unsigned j = 0; j < 40; ++j) {
            check(lifetimes[j].expired() == ((i + 1) * 8 > 40 + j),
                  "Each response owner lives until its final interleaved frame");
        }
    }
    check(queue.empty(), "All interleaved DATA drained");
}

void test_http1_fragmented_body_pipeline() {
    http::Router router;
    router.add(http::Method::Post, "/frag", [](const http::Request& req) {
        check(req.cookie("session") == "test" && req.query_bounded("a", 32) == "A B",
              "Fragmented HTTP/1.1 retains decoded headers and query");
        return http::Response::bytes_owned(req.body, "application/octet-stream");
    });
    router.add(http::Method::Get, "/after", [](const http::Request&) { return http::Response::text("next"); });
    router.add(http::Method::Get, "/path/{value}", [](const http::Request& req) {
        return http::Response::text(std::format("{}|{}", req.path, req.query_bounded("q", 32).value_or("")));
    });
    http::HttpServer server(router,{});
    server.bind_and_start("127.0.0.1",0,1);
    auto socket = sys::BlockingSocket::connect_tcp("127.0.0.1",server.bound_port(),3000);
    socket.write_all(as_bytes("POST /frag?a=A+B HTTP/1.1\r\nHost: localhost\r\nCookie: session=test\r\nContent-Length: 9\r\n\r"));
    check(!socket.poll_readable(20), "An incomplete header delimiter is not rejected");
    socket.write_all(as_bytes("\nabc"));
    check(!socket.poll_readable(20), "An incomplete body does not dispatch");
    socket.write_all(as_bytes("def"));
    check(!socket.poll_readable(20), "A second fragment still does not dispatch early");
    socket.write_all(as_bytes("ghiGET /after HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n"));
    auto one = read_loopback_response(socket, "POST");
    auto two = read_loopback_response(socket, "GET");
    check(one.status == 200 && std::ranges::equal(one.body, as_bytes("abcdefghi")) &&
          two.status == 200 && std::ranges::equal(two.body, as_bytes("next")),
          "HTTP/1.1 resumes body offsets and resets its scan for the pipelined request");
    for (const auto& [target, expected] : std::array{
        std::pair{"/path/a", "/path/a|"},
        std::pair{"/path/ab", "/path/ab|"},
        std::pair{"/path/abc", "/path/abc|"},
        std::pair{"/path/abcdefghijk", "/path/abcdefghijk|"},
        std::pair{"/path/file.aeds?q=a+b", "/path/file.aeds|a b"},
        std::pair{"/path/中文", "/path/中文|"},
        std::pair{"/path/%E4%B8%AD%E6%96%87", "/path/中文|"},
    }) {
        auto client = sys::BlockingSocket::connect_tcp("127.0.0.1", server.bound_port(), 3000);
        client.write_all(as_bytes(std::format("GET {} HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n", target)));
        const auto result = read_loopback_response(client, "GET");
        check(result.status == 200 && std::ranges::equal(result.body, as_bytes(expected)),
              "HTTP/1.1 target fast path retains decoded UTF-8, dotted paths and queries");
    }
    server.stop();
}

void test_http2_integrated_pipeline() {
    using namespace http2;
    http::Router router;
    router.add(http::Method::Get, "/hello", [](const http::Request& req) {
        return http::Response::text(req.query_bounded("name", 32) == "V3" ? "hello V3" : "hello");
    });
    router.add(http::Method::Get, "/large", [](const http::Request&) {
        return http::Response::text(std::string(110'000, 'Z'));
    });
    router.add(http::Method::Get, "/gzip-test", [](const http::Request&) {
        auto r = http::Response::text(std::string(4096, 'G'), 200, "text/plain; charset=utf-8");
        r.allow_dynamic_gzip = true;
        return r;
    }, {http::RatePolicy::None, false, false, true});
    router.add(http::Method::Post, "/echo", [](const http::Request& req) {
        return http::Response::bytes_owned(req.body, "application/octet-stream");
    });

    std::string sf_payload(128 * 1024, '\0');
    for (std::size_t i = 0; i < sf_payload.size(); ++i) sf_payload[i] = static_cast<char>('A' + (i % 26));
    router.add(http::Method::Get, "/sendfile", [sf_payload](const http::Request&) {
        auto f = sys::FileFd::create_unlinked_temp();
        f.write_all(as_bytes(sf_payload));
        http::Response r;
        r.status = 200;
        r.content_type = "application/octet-stream";
        r.sendfile_fd = f.release();
        r.sendfile_offset = 0;
        r.sendfile_length = sf_payload.size();
        r.sendfile_burst_bytes = 64 * 1024;
        r.sendfile_pace_bytes_per_sec = 8 * 1024 * 1024;
        return r;
    }, {http::RatePolicy::None, false, false, false});

    std::promise<void> started;
    auto started_ack = started.get_future();
    std::promise<void> unblock;
    auto gate = unblock.get_future().share();
    router.add(http::Method::Get, "/paused", [&](const http::Request&) {
        started.set_value();
        gate.wait();
        return http::Response::text("resumed");
    });

    std::promise<void> deferred_entered;
    auto deferred_entered_fut = deferred_entered.get_future();
    std::promise<void> deferred_cancelled;
    auto deferred_cancelled_fut = deferred_cancelled.get_future();
    router.add(http::Method::Get, "/deferred-cancel", [&](const http::Request& req) {
        check(req.allow_deferred_response, "HTTP/2 worker dispatch enables deferred responses");
        http::Response pending;
        pending.deferred_work = std::make_shared<http::Response::DeferredWorkRegistration>(
            [&](const http::Request&, std::stop_token cancel, http::Response::DeferredResume, http::Response::DeferredPost) {
                deferred_entered.set_value();
                std::jthread([cancel, &deferred_cancelled] {
                    for (int i = 0; i < 200 && !cancel.stop_requested(); ++i) {
                        std::this_thread::sleep_for(std::chrono::milliseconds(10));
                    }
                    if (cancel.stop_requested()) deferred_cancelled.set_value();
                }).detach();
            });
        return pending;
    }, {http::RatePolicy::None, false, false, false, true});

    constexpr http::RouteMetadata inline_read{http::RatePolicy::Query, false, false, true};
    std::atomic<unsigned> shield_visits{0}, inline_visits{0}, worker_visits{0};
    router.add(http::Method::Get, "/fast-read", [](const http::Request& req) {
        return http::Response::text(req.on_reactor_thread ? "inline" : "worker");
    }, inline_read);
    router.add(http::Method::Get, "/cold-read/{id:int}", [&](const http::Request& req) {
        if (req.on_reactor_thread) {
            ++inline_visits;
            return http::Response::defer_to_work_pool(http::WorkerLane::ColdArticle);
        }
        ++worker_visits;
        return http::Response::text(req.route_i32("id") == 7 && req.allow_deferred_response ? "resumed once" : "missing");
    }, inline_read);

    http::RequestPipelineConfig cfg;
    cfg.lease_is_current = []() { return true; };
    cfg.work_threads = 4;
    cfg.pre_route_shield = [&](const http::Request& req) -> std::optional<http::Response> {
        if (req.path == "/cold-read/7") ++shield_visits;
        return std::nullopt;
    };
    http::HttpServer server(router, std::move(cfg));
    server.bind_and_start("127.0.0.1", 0, 1);
    const auto port = server.bound_port();

    // 1. Both HTTP/1.1 and HTTP/2 prior knowledge share the exact same HttpServer port
    auto h1_res = http_loopback_request(port, "GET", "/hello?name=V3");
    check(h1_res.status == 200 && std::ranges::equal(h1_res.body, as_bytes("hello V3")),
          "HTTP/1.1 continues working on unified HttpServer port");

    // 1b. HTTP/1.1 adaptive large-body direct-recv (512 KiB POST) + keep-alive buffer reclamation + pipelined GET
    {
        std::string h1_big(512 * 1024 + 37, '\0');
        for (std::size_t i = 0; i < h1_big.size(); ++i) {
            h1_big[i] = static_cast<char>((i * 73 + 19) & 255);
        }
        auto sock = sys::BlockingSocket::connect_tcp("127.0.0.1", port, 3000);
        const std::string post_req = std::format(
            "POST /echo HTTP/1.1\r\nHost: 127.0.0.1:{}\r\nContent-Length: {}\r\nConnection: keep-alive\r\n\r\n",
            port, h1_big.size());
        sock.write_all(as_bytes(post_req));
        sock.write_all(as_bytes(h1_big));
        auto post_resp = read_loopback_response(sock, "POST");
        check(post_resp.status == 200 && std::ranges::equal(post_resp.body, as_bytes(h1_big)),
              "HTTP/1.1 adaptive 64 KiB direct-recv echoes 512 KiB POST bit-exact");
        // Reuse same keep-alive socket after post-request buffer shrink
        const std::string follow_get = std::format(
            "GET /hello?name=V3 HTTP/1.1\r\nHost: 127.0.0.1:{}\r\nConnection: close\r\n\r\n", port);
        sock.write_all(as_bytes(follow_get));
        auto get_resp = read_loopback_response(sock, "GET");
        check(get_resp.status == 200 && std::ranges::equal(get_resp.body, as_bytes("hello V3")),
              "HTTP/1.1 keep-alive connection stays healthy after large-body buffer shrink");
    }

    const std::vector<std::string> common{"--silent", "--show-error", "--fail", "--noproxy", "*",
        "--http2-prior-knowledge", "--max-time", "6", "--dump-header", "-"};
    auto request = [&](std::string_view path, std::span<const std::string> options = {},
                       std::span<const std::uint8_t> stdin_bytes = {}, std::size_t max_out = 256 * 1024) {
        auto args = common;
        args.insert(args.end(), options.begin(), options.end());
        args.push_back(std::format("http://127.0.0.1:{}{}", port, path));
        auto result = sys::run_subprocess("/usr/bin/curl", args, {}, stdin_bytes, 7000, max_out);
        const std::string text(result.stdout_bytes.begin(), result.stdout_bytes.end());
        check(result.exit_code == 0 && !result.timed_out && text.starts_with("HTTP/2 200"),
              std::format("curl HTTP/2 request failed for {}", path));
        return text;
    };

    check(request("/hello?name=V3").ends_with("\r\n\r\nhello V3"), "Integrated HTTP/2 GET reaches the router");
    const std::array<std::string, 1> head{"--head"};
    const auto headers = request("/hello", head);
    check(headers.ends_with("\r\n\r\n") && headers.contains("content-length: 5\r\n") &&
          headers.contains("x-content-type-options: nosniff\r\n") &&
          headers.contains("x-fsus-trace-id: "),
          "Integrated HTTP/2 HEAD sends security/trace headers and no DATA");
    check(request("/large").ends_with(std::string(110'000, 'Z')), "Integrated HTTP/2 GET crosses the initial window");

    // Gzip negotiation over integrated HTTP/2
    {
        const std::array<std::string, 2> gz_hdr{"-H", "Accept-Encoding: gzip"};
        const auto resp = request("/gzip-test", gz_hdr);
        const auto sep = resp.find("\r\n\r\n");
        check(sep != std::string::npos && resp.substr(0, sep).contains("content-encoding: gzip"),
              "Integrated HTTP/2 dynamic gzip header emitted");
        const auto body_bytes = as_bytes(std::string_view(resp).substr(sep + 4));
        auto ungz = zip::gzip_decompress(body_bytes);
        check(ungz.has_value() && ungz->size() == 4096 && (*ungz)[0] == 'G',
              "Integrated HTTP/2 dynamic gzip payload decompresses bit-exact");
    }

    // Progressive paced sendfile_fd delivery over integrated HTTP/2!
    check(request("/sendfile").ends_with(sf_payload),
          "Integrated HTTP/2 delivers paced 128 KiB sendfile_fd byte-for-byte");

    // 190 KB binary POST + 5 MB POST exceeding the old 4 MiB cap
    const std::array<std::string, 2> post{"--data-binary", "@-"};
    std::string upload(190'001, '\0');
    for (std::size_t i = 0; i < upload.size(); ++i) {
        upload[i] = static_cast<char>((i * 131 + i / 251) & 255);
    }
    check(request("/echo", post, as_bytes(upload)).ends_with(upload),
          "Integrated HTTP/2 binary POST crosses receive-buffer and flow-control boundaries byte-for-byte");

    std::string big_upload(5 * 1024 * 1024 + 17, 'Q');
    check(request("/echo", post, as_bytes(big_upload), 6 * 1024 * 1024).ends_with(big_upload),
          "Integrated HTTP/2 supports >4 MiB uploads and downloads matching HTTP/1.1 budget");

    // Paused blocking route on WorkPool does not block unrelated HTTP/2 or HTTP/1.1 requests
    auto paused = std::async(std::launch::async, [&] { return request("/paused"); });
    try {
        check(started_ack.wait_for(std::chrono::seconds(3)) == std::future_status::ready,
              "Integrated HTTP/2 worker enters gated route");
        check(request("/hello?name=V3").ends_with("\r\n\r\nhello V3"),
              "A paused HTTP/2 handler does not block unrelated HTTP/2 I/O");
    } catch (...) {
        unblock.set_value();
        paused.wait();
        throw;
    }
    unblock.set_value();
    check(paused.get().ends_with("\r\n\r\nresumed"), "Integrated HTTP/2 gated route completes after release");

    // Inline fast-path vs ColdArticle offload retaining single shield check
    check(request("/fast-read").ends_with("\r\n\r\ninline"), "Integrated HTTP/2 nonblocking route runs inline on I/O reactor");
    check(request("/cold-read/7").ends_with("\r\n\r\nresumed once") &&
          shield_visits == 1 && inline_visits == 1 && worker_visits == 1,
          "Integrated HTTP/2 cold lane retains admission without a second shield check");

    // Raw HTTP/2 wire check: fragmented preface + deferred_work RST_STREAM cancellation + PING ACK
    {
        auto h2_frame = [](std::uint8_t type, std::uint8_t flags, std::uint32_t stream,
                           std::span<const std::uint8_t> payload = {}) {
            std::vector<std::uint8_t> out(FrameHeaderSize + payload.size());
            (void)write_frame_header(std::span<std::uint8_t, FrameHeaderSize>(out.data(), FrameHeaderSize),
                                     static_cast<std::uint32_t>(payload.size()), type, flags, stream);
            if (!payload.empty()) std::memcpy(out.data() + FrameHeaderSize, payload.data(), payload.size());
            return out;
        };
        auto sock = sys::BlockingSocket::connect_tcp("127.0.0.1", port, 3000);
        sock.write_all(as_bytes("PRI * HTTP/"));
        check(!sock.poll_readable(20), "Fragmented HTTP/2 preface on shared port waits without premature response");
        sock.write_all(as_bytes("2.0\r\n\r\nSM\r\n\r\n"));
        sock.write_all(h2_frame(4, 0, 0)); // Empty peer SETTINGS
        // Build HEADERS for GET /deferred-cancel
        std::vector<std::uint8_t> blk = from_hex("828641096c6f63616c686f7374").value();
        blk.push_back(0x04); // static :path
        constexpr std::string_view p = "/deferred-cancel";
        blk.push_back(static_cast<std::uint8_t>(p.size()));
        for (char c : p) blk.push_back(static_cast<std::uint8_t>(c));
        sock.write_all(h2_frame(1, 5, 1, blk));
        check(deferred_entered_fut.wait_for(std::chrono::seconds(3)) == std::future_status::ready,
              "HTTP/2 deferred_work entered on shared worker pool");
        constexpr std::array<std::uint8_t, 4> cancel_code{0, 0, 0, 8};
        constexpr std::array<std::uint8_t, 8> ping_data{'p', 'i', 'n', 'g', '1', '2', '3', '4'};
        sock.write_all(h2_frame(3, 0, 1, cancel_code));
        sock.write_all(h2_frame(6, 0, 0, ping_data));
        check(deferred_cancelled_fut.wait_for(std::chrono::seconds(3)) == std::future_status::ready,
              "HTTP/2 RST_STREAM triggers stop_token for parked deferred_work");
        bool saw_ping_ack = false;
        for (int i = 0; i < 8 && !saw_ping_ack; ++i) {
            std::array<std::uint8_t, 9> hdr{};
            sock.read_exact(hdr);
            const std::size_t len = (std::size_t{hdr[0]} << 16) | (std::size_t{hdr[1]} << 8) | hdr[2];
            std::vector<std::uint8_t> pay(len);
            if (len > 0) sock.read_exact(pay);
            if (hdr[3] == 6 && (hdr[4] & 1) != 0 && std::ranges::equal(pay, ping_data)) saw_ping_ack = true;
        }
        check(saw_ping_ack, "HTTP/2 connection stays healthy after RST_STREAM cancellation");

        // Graceful shutdown emits GOAWAY(NO_ERROR) to connected HTTP/2 peer!
        auto stats = server.stats();
        check(stats.h2_connections_total >= 1 && stats.h2_streams_total >= 10 &&
              stats.pressure_level == http::ServerPressureLevel::Normal,
              "HttpServerStats records HTTP/2 connections, streams, and live pressure level");
        server.stop();
        bool saw_goaway = false;
        try {
            for (int i = 0; i < 4 && !saw_goaway; ++i) {
                std::array<std::uint8_t, 9> hdr{};
                sock.read_exact(hdr);
                const std::size_t len = (std::size_t{hdr[0]} << 16) | (std::size_t{hdr[1]} << 8) | hdr[2];
                std::vector<std::uint8_t> pay(len);
                if (len > 0) sock.read_exact(pay);
                if (hdr[3] == 7 && len >= 8 && pay[4] == 0 && pay[5] == 0 && pay[6] == 0 && pay[7] == 0) {
                    saw_goaway = true;
                }
            }
        } catch (...) {}
        check(saw_goaway, "HttpServer::stop() emits graceful GOAWAY(NO_ERROR) on live HTTP/2 connections");
    }

    // 2. Kill-switch: enable_http2 = false rejects HTTP/2 prior-knowledge preface as bad HTTP/1.1
    {
        http::RequestPipelineConfig no_h2_cfg;
        no_h2_cfg.enable_http2 = false;
        http::HttpServer h1_only(router, std::move(no_h2_cfg));
        h1_only.bind_and_start("127.0.0.1", 0, 1);
        auto sock = sys::BlockingSocket::connect_tcp("127.0.0.1", h1_only.bound_port(), 2000);
        sock.write_all(as_bytes(ClientPreface));
        auto resp = read_loopback_response(sock, "PRI");
        check(resp.status == 400, "enable_http2=false rejects h2c preface cleanly with HTTP/1.1 400");
        h1_only.stop();
    }

    // 3. Live closed-loop pressure adaptation: saturating query_limiter pushes dynamic SETTINGS(16) over wire
    {
        http::Router pressure_router;
        std::atomic<int> in_hold{0};
        std::promise<void> all_entered;
        auto all_entered_fut = all_entered.get_future();
        std::promise<void> release_hold;
        auto release_fut = release_hold.get_future().share();
        pressure_router.add(http::Method::Get, "/hold", [&](const http::Request&) {
            if (in_hold.fetch_add(1, std::memory_order_acq_rel) + 1 == 4) {
                all_entered.set_value();
            }
            release_fut.wait();
            return http::Response::text("released");
        }, {http::RatePolicy::Query, false, false, false});

        http::RequestPipelineConfig pcfg;
        pcfg.query_permits = 4;
        pcfg.work_threads = 6;
        pcfg.idle_keepalive_timeout_ms = 200; // 50ms periodic sweep for fast deterministic test
        pcfg.adaptive_transport = true;
        http::HttpServer pserver(pressure_router, std::move(pcfg));
        pserver.bind_and_start("127.0.0.1", 0, 1);

        auto h2_frame = [](std::uint8_t type, std::uint8_t flags, std::uint32_t stream,
                           std::span<const std::uint8_t> payload = {}) {
            std::vector<std::uint8_t> out(FrameHeaderSize + payload.size());
            (void)write_frame_header(std::span<std::uint8_t, FrameHeaderSize>(out.data(), FrameHeaderSize),
                                     static_cast<std::uint32_t>(payload.size()), type, flags, stream);
            if (!payload.empty()) std::memcpy(out.data() + FrameHeaderSize, payload.data(), payload.size());
            return out;
        };

        auto sock = sys::BlockingSocket::connect_tcp("127.0.0.1", pserver.bound_port(), 3000);
        sock.write_all(as_bytes(ClientPreface));
        sock.write_all(h2_frame(4, 0, 0)); // Peer empty SETTINGS
        sock.write_all(h2_frame(4, 1, 0)); // Peer SETTINGS ACK for initial server SETTINGS

        // Drain server's initial SETTINGS + WINDOW_UPDATE + SETTINGS ACK
        for (int i = 0; i < 3; ++i) {
            std::array<std::uint8_t, 9> hdr{};
            sock.read_exact(hdr);
            const std::size_t len = (std::size_t{hdr[0]} << 16) | (std::size_t{hdr[1]} << 8) | hdr[2];
            if (len > 0) {
                std::vector<std::uint8_t> pay(len);
                sock.read_exact(pay);
            }
        }

        // Open 4 concurrent /hold streams to saturate query_limiter (4/4 = 100% -> High pressure)
        std::vector<std::uint8_t> hold_blk = from_hex("828641096c6f63616c686f7374").value();
        hold_blk.push_back(0x04);
        constexpr std::string_view hp = "/hold";
        hold_blk.push_back(static_cast<std::uint8_t>(hp.size()));
        for (char c : hp) hold_blk.push_back(static_cast<std::uint8_t>(c));
        for (std::uint32_t id : {1u, 3u, 5u, 7u}) {
            sock.write_all(h2_frame(1, 5, id, hold_blk));
        }

        try {
            check(all_entered_fut.wait_for(std::chrono::seconds(3)) == std::future_status::ready,
                  "All 4 /hold streams saturated query_limiter");
            bool saw_throttled_settings = false;
            for (int i = 0; i < 8 && !saw_throttled_settings; ++i) {
                check(sock.poll_readable(1500), "Reactor periodic sweep pushes adaptive SETTINGS under High pressure");
                std::array<std::uint8_t, 9> hdr{};
                sock.read_exact(hdr);
                const std::size_t len = (std::size_t{hdr[0]} << 16) | (std::size_t{hdr[1]} << 8) | hdr[2];
                std::vector<std::uint8_t> pay(len);
                if (len > 0) sock.read_exact(pay);
                if (hdr[3] == 4 && hdr[4] == 0) {
                    for (std::size_t off = 0; off + 6 <= pay.size(); off += 6) {
                        const std::uint16_t k = static_cast<std::uint16_t>((std::uint16_t{pay[off]} << 8) | pay[off + 1]);
                        const std::uint32_t v = (std::uint32_t{pay[off + 2]} << 24) | (std::uint32_t{pay[off + 3]} << 16) |
                                                (std::uint32_t{pay[off + 4]} << 8) | pay[off + 5];
                        if (k == 3 && v == 16) saw_throttled_settings = true;
                    }
                }
            }
            const auto pstats = pserver.stats();
            check(saw_throttled_settings &&
                  pstats.pressure_level == http::ServerPressureLevel::High &&
                  pstats.h2_settings_adjustments_total >= 1,
                  "Live closed-loop pressure pushes SETTINGS(MAX_CONCURRENT_STREAMS=16) and updates stats");
        } catch (...) {
            release_hold.set_value();
            pserver.stop();
            throw;
        }
        release_hold.set_value();
        bool recovered = false;
        for (int i = 0; i < 30; ++i) {
            if (pserver.stats().pressure_level == http::ServerPressureLevel::Normal) {
                recovered = true;
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(25));
        }
        check(recovered, "Server pressure level recovers smoothly to Normal after saturation clears");
        pserver.stop();
    }

    std::cout << "  [PASS] Integrated HTTP/2 Pipeline (Shared Port h1+h2c, 512KB H1 Direct-Recv, Gzip, 128KB Paced Sendfile, 5MB POST, Cold/Deferred+RST Cancel, Live Pressure SETTINGS, Graceful GOAWAY, Kill-Switch)\n";
}

void test_markdown_summary_prefix() {
    const auto indexed = markdown::extract_for_search(
        "# Title\r\n> Plain \r\n~~~cpp\r\nint x = 1;\r\n~~~\r\n## Tail\n~~~\nignored");
    check(indexed.body_text == "Title\nPlain\nint x = 1;\n\nTail\n" &&
          indexed.headings == std::vector<std::string>{"Title", "Tail"} &&
          indexed.code_blocks == std::vector<std::string>{"int x = 1;\n"},
          "Search extraction still emits complete headings, body and closed code blocks");
    const auto parity = [](std::string_view input) {
        const auto full = markdown::extract_for_search(input);
        auto cut = std::min<std::size_t>(240, full.body_text.size());
        while (cut > 0 && cut < full.body_text.size() &&
               (static_cast<std::uint8_t>(full.body_text[cut]) & 0xC0u) == 0x80u) --cut;
        check(markdown::extract_summary(input) == full.body_text.substr(0, cut),
              "Bounded Markdown summary equals the full extraction's UTF-8 prefix");
    };
    for (const auto size : {0, 1, 236, 237, 238, 239, 240, 241, 4096}) {
        const std::string pad(static_cast<std::size_t>(size), 'a');
        const std::string body = pad + "长🙂 [link](path)\r\n";
        parity(body);
        parity("  ### " + body + "> quote\n");
        parity("~~~~cpp\r\n" + body + "~~~\r\n  ~~~~\r\n" + body);
        parity("prefix\n~~~cpp\n" + body + "unclosed");
        parity("  ```lang\n\n```\n" + body + body);
    }
    std::uint32_t seed = 0x6d4a12c3u;
    constexpr std::string_view pieces[] = {
        "普通🙂 line *em* [text](https://localhost/)\n", "  ### heading\r\n", "~~~~\r\n",
        "```cpp\n", "   ~~~~~ tail\r\n", "> quote\n", "- list entry\r\n", "\n", "  \t\r\n",
    };
    for (int trial = 0; trial < 1024; ++trial) {
        std::string text;
        for (unsigned j = 0; j < static_cast<unsigned>(trial % 48); ++j) {
            seed ^= seed << 13; seed ^= seed >> 17; seed ^= seed << 5;
            text.append(pieces[seed % std::size(pieces)]);
        }
        parity(text);
    }
}

void test_markdown_inline_run_boundaries() {
    using Pair = std::pair<std::string_view, std::string_view>;
    constexpr std::array cases{
        Pair{"&<>\"'", "&amp;&lt;&gt;&quot;&#39;"},
        Pair{R"(\*&)", "*&amp;"},
        Pair{"`a<&`", "<code>a&lt;&amp;</code>"},
        Pair{"$x+y$", "<span class=\"fsus-math-inline\">x+y</span>"},
        Pair{"[ok](/docs)", "<a href=\"/docs\" rel=\"noopener noreferrer\">ok</a>"},
        Pair{"![图](/image)", "<img src=\"/image\" alt=\"图\" loading=\"lazy\" />"},
        Pair{"**bold** _em_ ~~old~~", "<strong>bold</strong> <em>em</em> <del>old</del>"},
        Pair{"unclosed [ and ` and ~", "unclosed [ and ` and ~"},
    };
    for (std::size_t n = 0; n <= 40; ++n) {
        const std::string prefix(n, 'x');
        for (const auto& [input, output] : cases) {
            std::string line = prefix;
            line += input;
            line += " UTF-8 段落";
            std::string expected = "<p>" + prefix;
            expected += output;
            expected += " UTF-8 段落</p>\n";
            check(markdown::render_safe_html(line) == expected, "Markdown plain runs stop at inline syntax and escaping");
        }
    }
}

void test_zip_and_image_and_js() {
    std::string sample;
    for (int i = 0; i < 200; ++i) sample += "FsusBlogV3-FastDEFLATE-Level1-And-Level6-Test! ";
    auto sb = as_bytes(sample);
    auto gz1 = zip::gzip_compress(sb, 1);
    auto ungz1 = zip::gzip_decompress(gz1);
    check(ungz1.has_value() && crypto::fixed_time_equals(*ungz1, sb), "Fast level-1 Gzip roundtrip");
    auto gz6 = zip::gzip_compress(sb, 6);
    auto ungz6 = zip::gzip_decompress(gz6);
    check(ungz6.has_value() && crypto::fixed_time_equals(*ungz6, sb), "Level-6 Gzip roundtrip");

    const std::array<zip::ZipEntry, 4> entries = {{
        {"mimetype", std::vector<std::uint8_t>(sb.begin(), sb.end()), true},
        {"正文.txt", std::vector<std::uint8_t>(sb.begin(), sb.end()), false},
        {"tiny.bin", {0, 69, 255}, false},
        {"empty", {}, false},
    }};
    constexpr std::array<bool, 4> stored_at_level_1{true, false, true, true};
    for (int level : {0, 1}) {
        auto archive = zip::build_zip_archive(entries, level);
        auto unpacked = zip::read_zip_archive(archive);
        check(unpacked.has_value() && unpacked->size() == entries.size(), "ZIP archive roundtrip");
        for (std::size_t i = 0; i < entries.size(); ++i) {
            check((*unpacked)[i].path == entries[i].path && (*unpacked)[i].data == entries[i].data &&
                  (*unpacked)[i].store_uncompressed == (level == 0 || stored_at_level_1[i]),
                  "ZIP preserves file order, names, bytes and storage method");
        }
    }

    auto generated_entries = entries;
    generated_entries[0].store_uncompressed = false;
    const std::array<std::string, 4> paths{
        entries[0].path, entries[1].path, entries[2].path, entries[3].path};
    for (int level : {0, 1}) {
        std::size_t next = 0;
        auto generated = zip::build_zip_archive_generated(paths, [&](std::size_t i, auto& scratch) -> std::span<const std::uint8_t> {
            check(i == next++ && scratch.empty(), "Generated ZIP visits ordered, cleared entries");
            const auto& bytes = generated_entries[i].data;
            if (i + 1 == paths.size()) return bytes;
            scratch.insert(scratch.end(), bytes.begin(), bytes.end());
            return scratch;
        }, level);
        check(next == paths.size() && generated == zip::build_zip_archive(generated_entries, level),
              "Generated ZIP is byte-identical to materialized ZIP");
    }

    std::stop_source stop_archive;
    std::size_t generated_count = 0;
    auto cancelled = zip::build_zip_archive_generated(paths, [&](std::size_t i, auto&) -> std::span<const std::uint8_t> {
        if (++generated_count == 1) stop_archive.request_stop();
        return generated_entries[i].data;
    }, 1, 0, stop_archive.get_token());
    check(cancelled.empty() && generated_count == 1, "Cancelled ZIP skips later entries and returns no archive");

    std::size_t inspected = 0;
    auto over_budget = zip::build_zip_archive_generated(paths, [&](std::size_t i, auto&) -> std::span<const std::uint8_t> {
        ++inspected;
        return generated_entries[i].data;
    }, 1, 0, {}, [](std::size_t bytes) { return bytes <= 22; });
    check(over_budget.empty() && inspected == 1, "ZIP budget stops before later entries or sending partial bytes");

    image::RgbaBitmap bmp;
    bmp.width = 4;
    bmp.height = 4;
    bmp.pixels.resize(4 * 4 * 4, 255);
    for (std::size_t i = 0; i < 16; ++i) {
        bmp.pixels[i * 4 + 0] = static_cast<std::uint8_t>(i * 12);
        bmp.pixels[i * 4 + 1] = static_cast<std::uint8_t>(200 - i * 8);
        bmp.pixels[i * 4 + 2] = 90;
        bmp.pixels[i * 4 + 3] = 255;
    }
    auto png_bytes = image::encode_png(bmp);
    auto norm_png = image::normalize_media_image("test.png", image::MediaFormat::Png, png_bytes);
    check(norm_png.width == 4 && norm_png.height == 4 && image::matches_published_magic(norm_png.bytes, image::MediaFormat::Png), "PNG normalize");

    auto jpg_bytes = image::encode_jpeg_q90(bmp);
    auto norm_jpg = image::normalize_media_image("photo.jpg", image::MediaFormat::Jpeg, jpg_bytes);
    check(norm_jpg.width == 4 && norm_jpg.height == 4 && image::matches_published_magic(norm_jpg.bytes, image::MediaFormat::Jpeg), "JPEG Q90 normalize");

    auto webp_bytes = image::encode_lossless_webp(bmp);
    auto dec_webp = image::decode_static_webp(webp_bytes);
    check(dec_webp.has_value() && dec_webp->width == 4 && dec_webp->height == 4 && dec_webp->pixels == bmp.pixels, "Lossless VP8L WebP roundtrip");

    js::PurePluginRequest jreq{
        .id = "callout",
        .source = "export default { id: \"callout\", activate(ctx) { ctx.hooks.on(\"markdown.render.before\", (h) => h.next(h.payload.trim() + \"\\n\\nVerified!\")); } };",
        .markdown = "  # Title  ",
        .timeout_ms = 50,
    };
    auto jout = js::run_pure_plugin(jreq);
    check(jout.has_value() && *jout == "# Title\n\nVerified!", "ES Module activate + hooks.on");

    js::PurePluginRequest rand_req{
        .id = "nondet",
        .source = "export default { id: \"nondet\", hooks: { \"markdown.render.before\": (h) => String(Math.random()) } };",
        .markdown = "x",
        .timeout_ms = 50,
    };
    check(!js::run_pure_plugin(rand_req).has_value(), "Math.random deterministic block");
    std::cout << "  [PASS] Fast Level-1/6 DEFLATE/ZIP, PNG/JPEG/VP8L WebP Codecs & Deterministic ES Module JS Sandbox\n";
}

void test_wand_lsm_fspt_and_disk_spooled_wide_search() {
    // Generate 1,500 synthetic bilingual articles (newest-first)
    constexpr std::size_t N = 1500;
    std::vector<contracts::PublishedArticleRecord> docs;
    docs.reserve(N);
    for (std::size_t i = 0; i < N; ++i) {
        contracts::PublishedArticleRecord r;
        r.id = static_cast<std::int32_t>(N - i);
        r.revision = 1;
        r.revision_no = 1;
        r.published_generation = static_cast<std::int64_t>(r.id);
        r.publication_no = 1;
        r.views = static_cast<std::int32_t>((i * 37) % 1000);
        r.created_at_ms = 1730000000000LL - static_cast<std::int64_t>(i) * 60000LL;
        r.published_at_ms = r.created_at_ms;
        r.updated_at_ms = r.created_at_ms;
        r.category_id = static_cast<std::int32_t>((i % 5) + 1);
        r.category_name = std::format("Cat{}", r.category_id);
        if (r.id == 777) {
            r.title = "Quantum BlockMax WAND 繁體軟體架構";
            r.summary = "深度剖析 Block-Max WAND 與增量 LSM 檢索索引。";
            r.body_markdown = "使用硬件加速 SHA256 與 64-doc 區塊剪枝，達成毫秒級全站檢索。";
        } else if (r.id == 333) {
            r.title = "Quantum Compiler Optimization Guide";
            r.summary = "ThinLTO and PGO for native engines.";
            r.body_markdown = "Regular engineering article discussing compiler pipelines and software performance.";
        } else {
            r.title = std::format("Engineering Article #{} Systems Architecture", r.id);
            r.summary = std::format("Summary notes for module {} with C++23 runtime telemetry.", r.id);
            r.body_markdown = std::format(
                "Paragraph body for document {}. Covers storage engines, HTTP reactor loops, "
                "and PostgreSQL binary wire format batch {}.", r.id, r.id % 17);
        }
        r.tags.push_back({static_cast<std::int32_t>((i % 8) + 1), std::format("Tag{}", (i % 8) + 1), ""});
        docs.push_back(std::move(r));
    }

    // 1. Build generation 1 with tight wide_ram_cap_bytes (32 KiB) to exercise disk-spooled wide corpus!
    contracts::PublicSearchEngine eng1;
    eng1.build_incremental(1, docs, nullptr, true, true, 32 * 1024);
    auto st1 = eng1.build_stats();
    check(st1.total_docs == N && st1.analyzed_docs == N && st1.reused_docs == 0, "Initial full LSM build stats");
    check(st1.wide_spooled_to_disk, "Wide corpus auto-spools to unlinked temp file above RAM cap");
    check(eng1.wide_shard_page_count() >= 1, "Wide shard page count >= 1");
    for (std::size_t p = 0; p < eng1.wide_shard_page_count(); ++p) {
        auto bytes = eng1.read_wide_shard_page_bytes(p);
        check(bytes.has_value() && !bytes->empty(), "Disk-spooled wide shard pread succeeds");
        check(to_lower_hex(crypto::Sha256::hash(*bytes)) == eng1.wide_shard_page_sha256(p),
              "Disk-spooled wide shard SHA-256 bit-exact");
    }

    // 2. Block-Max WAND multi-term + SC/TC search ("软体" matches Traditional "軟體" via BMP table!) + lazy snippet extraction
    auto page = eng1.search_page("quantum 软体", std::nullopt, std::nullopt, false, 0, 10);
    check(!page.page_hits.empty() && page.page_hits[0].article_id == 777,
          "Block-Max WAND ranks multi-term SC/TC hit #777 first");
    check(!page.page_hits[0].snippet.empty() && !page.page_hits[0].highlights.empty(),
          "Lazy snippet & UTF-16 highlights populated on returned page");

    // Single-term high-frequency query over 1,500 docs -> verify WAND Top-K + cache SingleFlight
    auto broad = eng1.search_page("engineering", std::nullopt, std::nullopt, false, 0, 10);
    check(broad.page_hits.size() == 10 && broad.total_matches >= 1400 && broad.has_more,
          "Block-Max WAND broad 1500-doc query returns top 10 with has_more");

    std::atomic<int> compute_calls{0};
    {
        std::vector<std::jthread> workers;
        for (int t = 0; t < 8; ++t) {
            workers.emplace_back([&]() {
                auto f = eng1.get_or_compute_cached_frame("v2|q=quantum|p=0", [&]() {
                    compute_calls.fetch_add(1, std::memory_order_relaxed);
                    std::this_thread::sleep_for(std::chrono::milliseconds(15));
                    return eng1.encode_public_search_v2_frame(1, page.total_matches, page.page_hits, docs);
                });
                check(f && !f->empty(), "PublicSearchCache returns valid frame");
            });
        }
    }
    check(compute_calls.load() == 1, "PublicSearchCache SingleFlight deduplicated 8 concurrent callers to 1");

    // 3. LSM Incremental Rebuild: modify 1 doc (#777) + add 1 new doc (#1501) + delete 1 doc (#333)
    auto docs2 = docs;
    std::erase_if(docs2, [](const auto& a) { return a.id == 333; });
    for (auto& a : docs2) {
        if (a.id == 777) {
            a.revision = 2;
            a.title = "Quantum BlockMax WAND Updated V2";
        }
    }
    contracts::PublishedArticleRecord added = docs2.front();
    added.id = 1501;
    added.published_generation = 1501;
    added.title = "Freshly Published Hypernova Engine";
    added.body_markdown = "Unique hypernova keyword for incremental LSM test.";
    docs2.insert(docs2.begin(), std::move(added));

    contracts::PublicSearchEngine eng2;
    eng2.build_incremental(2, docs2, &eng1, true, true, 32 * 1024 * 1024);
    auto st2 = eng2.build_stats();
    check(st2.total_docs == N && st2.reused_docs == N - 2 && st2.analyzed_docs == 2,
          "LSM incremental build reuses N-2 unchanged docs and analyzes only 2");
    check(st2.segment_count == 2, "LSM incremental build appends delta segment");

    auto hit_added = eng2.search_page("hypernova", std::nullopt, std::nullopt, false, 0, 10);
    check(hit_added.total_matches == 1 && hit_added.page_hits[0].article_id == 1501, "New doc searchable in delta segment");
    auto hit_deleted = eng2.search_page("compiler", std::nullopt, std::nullopt, false, 0, 10);
    for (const auto& h : hit_deleted.page_hits) {
        check(h.article_id != 333, "Deleted doc masked out by 64-bit tombstone bitset");
    }

    // 4. FSPT v4 Binary Delta Patch roundtrip (gen 1 -> gen 2)
    auto delta = eng2.local_fspk_delta_for(eng1.local_fspk_etag());
    check(delta.has_value() && !delta->empty(), "FSPT v4 delta patch generated for previous ETag");
    auto reconstructed = contracts::apply_fspk_delta_patch(eng1.local_fspk_package(), *delta);
    check(reconstructed.has_value() && crypto::fixed_time_equals(*reconstructed, eng2.local_fspk_package()),
          "FSPT v4 delta patch reconstructs gen 2 FSPK corpus bit-for-bit");

    auto check_worker_parity = [&](const auto& serial, const auto& parallel, const auto& corpus, std::int64_t gen,
                                  bool compare_ranking = true) {
        check(std::ranges::equal(serial.local_fspk_package(), parallel.local_fspk_package()) &&
              serial.local_fspk_etag() == parallel.local_fspk_etag(),
              "Serial and parallel search builds emit identical local corpus bytes");
        check(serial.local_fspk_page_count() == parallel.local_fspk_page_count(), "Local shard count matches");
        for (std::size_t p = 0; p < serial.local_fspk_page_count(); ++p) {
            check(std::ranges::equal(serial.local_fspk_page(p), parallel.local_fspk_page(p)) &&
                  std::ranges::equal(serial.local_fspk_page_gzip(p), parallel.local_fspk_page_gzip(p)),
                  "Serial and parallel local shard bytes match");
        }
        check(std::ranges::equal(serial.wide_manifest_frame(), parallel.wide_manifest_frame()) &&
              serial.wide_manifest_digest() == parallel.wide_manifest_digest() &&
              serial.wide_shard_page_count() == parallel.wide_shard_page_count(),
              "Serial and parallel search builds emit identical wide manifest and page count");
        for (std::size_t p = 0; p < serial.wide_shard_page_count(); ++p) {
            auto serial_page = serial.read_wide_shard_page_bytes(p);
            auto parallel_page = parallel.read_wide_shard_page_bytes(p);
            check(serial_page.has_value() && parallel_page.has_value() && serial_page == parallel_page &&
                  serial.wide_shard_page_sha256(p) == parallel.wide_shard_page_sha256(p),
                  "Serial and parallel wide shard bytes and digest match");
        }
        if (!compare_ranking) return;
        for (std::string_view query : {"quantum 软体", "engineering", "hypernova"}) {
            for (bool latest : {false, true}) {
                const auto x = serial.search_page(query, std::nullopt, std::nullopt, latest, 0, 10);
                const auto y = parallel.search_page(query, std::nullopt, std::nullopt, latest, 0, 10);
                check(x.has_more == y.has_more &&
                      serial.encode_public_search_v2_frame(gen, x.total_matches, x.page_hits, corpus, {},
                          x.total_relation, x.primary_count, x.relaxed_count) ==
                      parallel.encode_public_search_v2_frame(gen, y.total_matches, y.page_hits, corpus, {},
                          y.total_relation, y.primary_count, y.relaxed_count),
                      "Serial and parallel search ranking, highlights and encoded results match");
            }
        }
    };

    contracts::PublicSearchEngine serial_cold;
    contracts::PublicSearchEngine parallel_cold;
    serial_cold.build_incremental(1, docs, nullptr, true, true, 32 * 1024, 1);
    parallel_cold.build_incremental(1, docs, nullptr, true, true, 32 * 1024, 4);
    check_worker_parity(serial_cold, parallel_cold, docs, 1);

    auto edited = docs;
    for (std::size_t i = 0; i < 64; ++i) {
        ++edited[i].revision;
        edited[i].body_markdown = std::string(std::string_view(edited[i].body_markdown)) +
            " Updated architecture hypernova.";
    }
    contracts::PublicSearchEngine serial_delta;
    contracts::PublicSearchEngine parallel_delta;
    serial_delta.build_incremental(2, edited, &serial_cold, true, true, 32 * 1024, 1);
    parallel_delta.build_incremental(2, edited, &parallel_cold, true, true, 32 * 1024, 4);
    check(serial_delta.build_stats().analyzed_docs == 64 && parallel_delta.build_stats().analyzed_docs == 64 &&
          parallel_delta.build_stats().reused_docs == N - 64, "Parallel incremental build analyzes only changed documents");
    check_worker_parity(serial_delta, parallel_delta, edited, 2);
    auto serial_patch = serial_delta.local_fspk_delta_for(serial_cold.local_fspk_etag());
    auto parallel_patch = parallel_delta.local_fspk_delta_for(parallel_cold.local_fspk_etag());
    check(serial_patch.has_value() == parallel_patch.has_value() &&
          (!serial_patch || std::ranges::equal(*serial_patch, *parallel_patch)),
          "Serial and parallel incremental builds emit identical FSPT patches");

    {
        // More than 32 uncached shards exercises actual shard worker fanout
        // on both the cold build and a warm update with a small reused tail.
        constexpr std::size_t kPages = 34;
        constexpr std::size_t kChangedPages = 32;
        constexpr auto kDocsPerPage = wire::limits::SearchIndexPageSize;
        std::vector<contracts::PublishedArticleRecord> sharded(kPages * kDocsPerPage, docs.front());
        for (std::size_t i = 0; i < sharded.size(); ++i) {
            sharded[i].id = static_cast<std::int32_t>(i + 1);
        }
        contracts::PublicSearchEngine serial, parallel;
        serial.build_incremental(1, sharded, nullptr, true, true, 1, 1);
        parallel.build_incremental(1, sharded, nullptr, true, true, 1, 4);
        check(serial.local_fspk_page_count() == kPages &&
              serial.build_stats().wide_spooled_to_disk && parallel.build_stats().wide_spooled_to_disk,
              "Parallel shard regression fixture fans out and spools wide pages");
        check_worker_parity(serial, parallel, sharded, 1);
        check(!serial.wide_manifest_frame_gzip().empty() &&
              std::ranges::equal(serial.wide_manifest_frame_gzip(), parallel.wide_manifest_frame_gzip()) &&
              !serial.local_fspk_page_gzip(0).empty(),
              "Compressed wide manifest and local shard are exercised");

        for (std::size_t p = 0; p < kChangedPages; ++p) ++sharded[p * kDocsPerPage].revision;
        contracts::PublicSearchEngine serial_next, parallel_next;
        serial_next.build_incremental(2, sharded, &serial, true, true, 1, 1);
        parallel_next.build_incremental(2, sharded, &parallel, true, true, 1, 4);
        check(serial_next.build_stats().reused_fspk_pages == kPages - kChangedPages &&
              parallel_next.build_stats().reused_fspk_pages == kPages - kChangedPages &&
              parallel_next.build_stats().wide_spooled_to_disk,
              "Warm shard build preserves unchanged pages and spools wide corpus");
        check_worker_parity(serial_next, parallel_next, sharded, 2);
        const auto sp = serial_next.local_fspk_delta_for(serial.local_fspk_etag());
        const auto pp = parallel_next.local_fspk_delta_for(parallel.local_fspk_etag());
        check(sp && pp && std::ranges::equal(*sp, *pp),
              "Parallel encoding emits identical first-page FSPT patch");
        for (std::size_t p = 1; p < kPages; ++p) {
            const auto sv = serial_next.local_fspk_v2_patch_for(p, 1, serial.local_fspk_page_etag(p));
            const auto pv = parallel_next.local_fspk_v2_patch_for(p, 1, parallel.local_fspk_page_etag(p));
            check(sv.has_value() == (p < kChangedPages) && sv.has_value() == pv.has_value() &&
                  (!sv || (sv->target_digest_hex == pv->target_digest_hex &&
                           std::ranges::equal(sv->bytes, pv->bytes))),
                  "Parallel encoding emits identical continuation patches only for changed pages");
        }
    }

    {
        // Warm reuse after no edit, a tail edit, a front edit and tail
        // removal must still hash the exact ordered raw page concatenation.
        std::vector<contracts::PublishedArticleRecord> corpus(docs.begin(), docs.end());
        contracts::PublicSearchEngine previous;
        previous.build_incremental(1, corpus, nullptr, true, false, 1, 1);
        auto check_etag = [&](std::int64_t gen) {
            contracts::PublicSearchEngine warm, cold;
            warm.build_incremental(gen, corpus, &previous, true, false, 1, 1);
            cold.build_incremental(gen, corpus, nullptr, true, false, 1, 1);
            std::vector<std::uint8_t> raw_corpus;
            for (std::size_t p = 0; p < cold.local_fspk_page_count(); ++p) {
                const auto bytes = cold.local_fspk_page(p);
                check(std::ranges::equal(bytes, warm.local_fspk_page(p)),
                      "Warm and cold builds emit the same raw page bytes");
                raw_corpus.insert(raw_corpus.end(), bytes.begin(), bytes.end());
            }
            const auto expected = std::format("\"{}\"", to_lower_hex(crypto::Sha256::hash(raw_corpus)));
            check(warm.local_fspk_page_count() == cold.local_fspk_page_count() &&
                  warm.local_fspk_etag() == expected && cold.local_fspk_etag() == expected,
                  "Whole-corpus ETag is SHA-256 of the ordered raw page bytes");
            previous = std::move(warm);
        };
        check_etag(2);
        ++corpus.back().revision;
        check_etag(3);
        ++corpus.front().revision;
        check_etag(4);
        corpus.resize(1200);
        check_etag(5);
        corpus.clear();
        check_etag(6);
        check_etag(7);
    }

    {
        // Pin the legacy corpus bytes with overlapping title/body positions,
        // repeated terms, Unicode folds, and an incremental dirty-shard update.
        constexpr std::size_t kPages = 40;
        constexpr auto kPerPage = wire::limits::SearchIndexPageSize;
        std::vector<contracts::PublishedArticleRecord> corpus(kPages * kPerPage, docs.front());
        for (std::size_t i = 0; i < corpus.size(); ++i) {
            corpus[i].id = static_cast<std::int32_t>(i + 1);
            if (i % 4 == 0) {
                corpus[i].title = "ABC ABC 中文ＡＢＣ 世界";
                corpus[i].body_markdown = "ABC *ABC* 中文ABC 世界 世界 ABC. Straße ﬃ";
            }
        }
        contracts::PublicSearchEngine base, updated;
        base.build_incremental(1, corpus, nullptr, true, true, 1, 4);
        check(base.local_fspk_page_count() == kPages, "Posting fixture page geometry");
        for (std::size_t p = 0; p < kPages; ++p) ++corpus[p * kPerPage].revision;
        updated.build_incremental(2, corpus, &base, true, true, 1, 4);
        check(updated.build_stats().analyzed_docs == kPages &&
              updated.build_stats().reused_fspk_pages == 0,
              "Posting fixture rebuilds every shard with retained document analysis");
        crypto::Sha256 gzip_hash, patch_hash;
        const auto head = updated.local_fspk_delta_for(base.local_fspk_etag());
        check(head.has_value(), "Posting fixture produces its first-page patch");
        patch_hash.update(*head);
        for (std::size_t p = 0; p < kPages; ++p) {
            gzip_hash.update(updated.local_fspk_page_gzip(p));
            if (p == 0) continue;
            const auto part = updated.local_fspk_v2_patch_for(p, 1, base.local_fspk_page_etag(p));
            check(part.has_value(), "Posting fixture produces each continuation patch");
            patch_hash.update(part->bytes);
        }
        check(updated.local_fspk_etag() == "\"d3dd8e3bb5c3e78951ab734527dfcb2bd26030b82dd9af112d58a6b79adc3c3d\"" &&
              updated.wide_manifest_digest() == "5b5b72753d7049c71848f42c2cde24c7677192e0f2cf1265f67d82fbd6942256" &&
              to_lower_hex(gzip_hash.finalize()) == "8ebfe49192674620febb2fc79ce6eee5ad05c9525330b606f58ebaac429e597e" &&
              to_lower_hex(patch_hash.finalize()) == "c7bf2d521f19c3b900730fb9fa1f92699b39ceeb256a2af56924deb4701e18ae",
              "Canonical posting positions preserve legacy raw, wide, gzip and patch bytes");
    }

    {
        // Tiny budget forces the production spool path without a large fixture.
        auto corpus = std::span(docs).first(400);
        contracts::PublicSearchEngine original, same, edited_index, ram, spilled, wide_only;
        original.build_incremental(10, corpus, nullptr, true, true, 1, 1);
        same.build_incremental(11, corpus, &original, true, true, 1, 1);
        const auto start_slice = original.wide_shard_spool_slice(0);
        const auto same_slice = same.wide_shard_spool_slice(0);
        const auto old_bytes = original.read_wide_shard_page_bytes(0);
        check(start_slice && same_slice && old_bytes && start_slice->fd == same_slice->fd &&
              same_slice->offset == start_slice->offset && same_slice->length == start_slice->length &&
              same.wide_manifest_digest() == original.wide_manifest_digest() &&
              !std::ranges::equal(same.wide_manifest_frame(), original.wide_manifest_frame()),
              "Unchanged bytes share a file but versioned manifest differs");
        for (std::size_t p = 0; p < same.wide_shard_page_count(); ++p) {
            auto src = original.read_wide_shard_page_bytes(p);
            auto dst = same.read_wide_shard_page_bytes(p);
            check(src && dst && src == dst, "Shared spool returns all original shard bytes");
        }

        auto changed = std::vector(corpus.begin(), corpus.end());
        ++changed.back().revision; // Lowest ID is on the first corpus page.
        edited_index.build_incremental(12, changed, &same, true, true, 1, 1);
        const auto new_slice = edited_index.wide_shard_spool_slice(0);
        const auto new_bytes = edited_index.read_wide_shard_page_bytes(0);
        check(new_slice && new_bytes && new_slice->fd != same_slice->fd && new_bytes != old_bytes &&
              original.read_wide_shard_page_bytes(0) == old_bytes,
              "Changed bytes use a distinct file without disturbing old readers");
        original = contracts::PublicSearchEngine{};
        check(same.read_wide_shard_page_bytes(0) == old_bytes &&
              edited_index.read_wide_shard_page_bytes(0) == new_bytes,
              "Old file remains readable through its remaining snapshot owner");

        ram.build_incremental(13, corpus, nullptr, true, true, 32 * 1024 * 1024, 1);
        spilled.build_incremental(14, corpus, &ram, true, true, 1, 1);
        check(!ram.wide_shard_spool_slice(0) && spilled.wide_shard_spool_slice(0) &&
              spilled.read_wide_shard_page_bytes(0) == old_bytes,
              "RAM to disk transition creates a compatible spool");
        wide_only.build_incremental(15, corpus, &same, false, true, 1, 1);
        contracts::PublicSearchEngine wide_only_next;
        wide_only_next.build_incremental(16, corpus, &wide_only, false, true, 1, 1);
        const auto wide_slice = wide_only.wide_shard_spool_slice(0);
        const auto wide_next_slice = wide_only_next.wide_shard_spool_slice(0);
        check(wide_slice && wide_next_slice && wide_slice->fd == wide_next_slice->fd &&
              wide_only_next.local_fspk_page_count() == 0 &&
              wide_only_next.read_wide_shard_page_bytes(0) == old_bytes,
              "Wide-only unchanged rebuild preserves identical file reuse");
        check(wide_only_next.build_stats().reused_fspk_pages == wide_only_next.wide_shard_page_count(),
              "Wide-only unchanged rebuild skips encoding every spooled page");

        const auto expect_wide_equal = [](const auto& fast, const auto& fresh) {
            check(fast.wide_shard_page_count() == fresh.wide_shard_page_count() &&
                  fast.wide_manifest_digest() == fresh.wide_manifest_digest() &&
                  std::ranges::equal(fast.wide_manifest_frame(), fresh.wide_manifest_frame()) &&
                  std::ranges::equal(fast.wide_manifest_frame_gzip(), fresh.wide_manifest_frame_gzip()),
                  "Wide manifest bytes and digest equal a fresh rebuild");
            for (std::size_t i = 0; i < fresh.wide_shard_page_count(); ++i) {
                auto reference = fresh.read_wide_shard_page_bytes(i);
                check(reference && fast.read_wide_shard_page_bytes(i) == reference,
                      "Each wide shard matches a fresh rebuild");
            }
        };
        contracts::PublicSearchEngine fresh, changed_wide, removed_wide, back_in_ram, restored_local;
        fresh.build_incremental(16, corpus, nullptr, false, true, 1, 1);
        expect_wide_equal(wide_only_next, fresh);
        wide_only = contracts::PublicSearchEngine{};
        check(wide_only_next.read_wide_shard_page_bytes(0) == old_bytes,
              "An unchanged wide-only reader owns its shared descriptor");
        changed_wide.build_incremental(17, changed, &wide_only_next, false, true, 1, 1);
        fresh.build_incremental(17, changed, nullptr, false, true, 1, 1);
        expect_wide_equal(changed_wide, fresh);
        const auto changed_slice = changed_wide.wide_shard_spool_slice(0);
        check(changed_slice && changed_slice->fd != wide_next_slice->fd,
              "An edited wide-only page does not reuse the old file");
        changed.pop_back();
        removed_wide.build_incremental(18, changed, &wide_only_next, false, true, 1, 1);
        fresh.build_incremental(18, changed, nullptr, false, true, 1, 1);
        expect_wide_equal(removed_wide, fresh);
        constexpr std::size_t ram_cap = 32 * 1024 * 1024;
        back_in_ram.build_incremental(19, corpus, &wide_only_next, false, true, ram_cap, 1);
        fresh.build_incremental(19, corpus, nullptr, false, true, ram_cap, 1);
        expect_wide_equal(back_in_ram, fresh);
        check(!back_in_ram.wide_shard_spool_slice(0) && back_in_ram.wide_shard_page(0),
              "A larger RAM budget restores resident wide pages");
        restored_local.build_incremental(20, corpus, &wide_only_next, true, true, 1, 1);
        fresh.build_incremental(20, corpus, nullptr, true, true, 1, 1);
        expect_wide_equal(restored_local, fresh);
        check(restored_local.local_fspk_page_count() == fresh.local_fspk_page_count() &&
              restored_local.local_fspk_page_count() > 0 &&
              restored_local.local_fspk_etag() == fresh.local_fspk_etag(),
              "Enabling local again rebuilds its resident pages and aggregate digest");
        for (std::size_t i = 0; i < fresh.local_fspk_page_count(); ++i) {
            check(std::ranges::equal(restored_local.local_fspk_page_gzip(i), fresh.local_fspk_page_gzip(i)),
                  "Restored local gzip pages match a fresh build");
        }

        contracts::PublicSearchEngine local_from_ram;
        local_from_ram.build_incremental(20, corpus, &back_in_ram, true, true, ram_cap, 1);
        expect_wide_equal(local_from_ram, fresh);
        check(local_from_ram.build_stats().reused_fspk_pages == fresh.local_fspk_page_count() &&
              local_from_ram.local_fspk_etag() == fresh.local_fspk_etag(),
              "Restoring local after wide-only in RAM reuses raw pages and their digests");
        bool found_gzip = false;
        for (std::size_t i = 0; i < fresh.local_fspk_page_count(); ++i) {
            found_gzip |= !fresh.local_fspk_page_gzip(i).empty();
            check(std::ranges::equal(local_from_ram.local_fspk_page_gzip(i), fresh.local_fspk_page_gzip(i)),
                  "Restoring local after wide-only in RAM produces the canonical gzip");
        }
        check(found_gzip, "Wide-only RAM transition exercises a compressible page");
    }

    // Opt-in: exercise the real 64 MiB local and 32 MiB wide budgets.
    if (sys::getenv_opt("FSUSBLOG_SEARCH_OVER_CAP_SELFTEST") == "1") {
        constexpr std::size_t wide_cap = 32uz * 1024 * 1024;
        std::vector<contracts::PublishedArticleRecord> corpus(9000, docs.front());
        std::string body;
        for (int i = 0; i < 2400; ++i) body += std::format("token{} ", i % 96);
        for (std::size_t i = 0; i < corpus.size(); ++i) {
            corpus[i].id = static_cast<std::int32_t>(i + 1);
            corpus[i].body_markdown = body;
        }
        contracts::PublicSearchEngine base, unchanged;
        base.build_incremental(21, corpus, nullptr, true, true, wide_cap, 4);
        unchanged.build_incremental(22, corpus, &base, true, true, wide_cap, 4);
        check(base.local_fspk_page_count() == 0 && unchanged.local_fspk_page_count() == 0 &&
              unchanged.wide_shard_page_count() == base.wide_shard_page_count() &&
              unchanged.build_stats().reused_fspk_pages == unchanged.wide_shard_page_count() &&
              unchanged.wide_manifest_digest() == base.wide_manifest_digest() &&
              !std::ranges::equal(unchanged.wide_manifest_frame(), base.wide_manifest_frame()),
              "Default over-capacity rebuild skips all shard encoding but renews its manifest");
        std::size_t bytes = 0;
        for (std::size_t j = 0; j < base.wide_shard_page_count(); ++j) {
            const auto a = base.wide_shard_spool_slice(j);
            const auto b = unchanged.wide_shard_spool_slice(j);
            check(a && b && a->fd == b->fd && a->offset == b->offset && a->length == b->length &&
                  unchanged.read_wide_shard_page_bytes(j) == base.read_wide_shard_page_bytes(j),
                  "Default over-capacity rebuild keeps each file slice unchanged");
            bytes += a->length;
        }
        check(bytes > wire::limits::SearchCorpusTotalBytes, "Fixture exceeds local artifact byte cap");
        base = contracts::PublicSearchEngine{};

        auto stays_under_cap = std::span(corpus).first(8000);
        contracts::PublicSearchEngine smaller;
        smaller.build_incremental(23, stays_under_cap, &unchanged, true, true, wide_cap, 4);
        check(smaller.local_fspk_page_count() > 0 && smaller.wide_shard_spool_slice(0) &&
              smaller.wide_manifest_digest() != unchanged.wide_manifest_digest(),
              "Deleting enough docs restores local artifacts without dropping wide disk backing");
        for (std::size_t j = 0; j < smaller.local_fspk_page_count(); ++j) {
            auto from_disk = smaller.read_wide_shard_page_bytes(j);
            check(from_disk && std::ranges::equal(smaller.local_fspk_page(j), *from_disk),
                  "Restored local pages agree byte-for-byte with wide pages");
        }
    }

    // Every indexed input invalidates independently, even when revision is
    // unchanged. Same-length body edits must compare contents, not size.
    std::array fields{docs[0], docs[1]};
    contracts::PublicSearchEngine fields_baseline;
    fields_baseline.build_incremental(1, fields, nullptr, true, true, 32 * 1024, 1);
    auto expect_search_reuse = [&](auto modify, bool expect_reuse) {
        auto changed = fields;
        modify(changed[0]);
        contracts::PublicSearchEngine warm, cold;
        warm.build_incremental(2, changed, &fields_baseline, true, true, 32 * 1024, 1);
        cold.build_incremental(2, changed, nullptr, true, true, 32 * 1024, 1);
        check(warm.build_stats().reused_docs == (expect_reuse ? 2uz : 1uz),
              "Search reuse tracks the exact indexed fields");
        // Compare serialized corpus bytes across layouts. Ranking parity
        // above compares serial and parallel runs with the same history.
        check_worker_parity(cold, warm, changed, 2, expect_reuse);
    };
    expect_search_reuse([](auto& a) { a.id += 10000; }, false);
    expect_search_reuse([](auto& a) { ++a.revision; }, false);
    expect_search_reuse([](auto& a) { ++a.published_generation; }, false);
    expect_search_reuse([](auto& a) { ++a.published_at_ms; }, false);
    expect_search_reuse([](auto& a) { ++a.category_id; }, false);
    expect_search_reuse([](auto& a) { a.category_name += " renamed"; }, false);
    expect_search_reuse([](auto& a) { a.title += " edited"; }, false);
    expect_search_reuse([](auto& a) { a.summary += " edited"; }, false);
    expect_search_reuse([](auto& a) {
        const auto body = std::string_view(a.body_markdown);
        a.body_markdown = std::string(body);
        check(!body.empty() && std::string_view(a.body_markdown).data() != body.data(),
              "Equal-body fixture uses independent immutable storage");
    }, true);
    expect_search_reuse([](auto& a) {
        auto body = std::string(std::string_view(a.body_markdown));
        body.front() = 'Z';
        a.body_markdown = std::move(body);
    }, false);
    {
        contracts::PublishedArticleRecord retained;
        {
            contracts::PublishedArticleRecord original;
            original.body_markdown = "Original article body owned by two snapshots.";
            retained = original;
            check(std::string_view(retained.body_markdown).data() ==
                    std::string_view(original.body_markdown).data(), "Identical article copies share body storage");
            original.body_markdown = "Replacement article body.";
        }
        check(std::string_view(retained.body_markdown) == "Original article body owned by two snapshots.",
                "Retained article body survives replacement and destruction of the original");
    }
    expect_search_reuse([](auto& a) { ++a.tags.front().id; }, false);
    expect_search_reuse([](auto& a) { a.tags.front().name += " renamed"; }, false);
    expect_search_reuse([](auto& a) { a.tags.push_back({42, "new tag", ""}); }, false);
    expect_search_reuse([](auto& a) { a.tags.front().description = "not indexed"; }, true);

    std::cout << "  [PASS] Serial/parallel search parity (1500 docs cold, 64 changes incremental)\n";
    if (sys::getenv_opt("FSUSBLOG_SEARCH_BENCH_COMPARE") == "1") {
        std::array<std::array<double, 3>, 2> samples{};
        for (std::size_t round = 0; round < 3; ++round) {
            for (std::size_t offset = 0; offset < 2; ++offset) {
                const auto mode = (round + offset) % 2;
                contracts::PublicSearchEngine engine;
                const auto start = std::chrono::steady_clock::now();
                engine.build_incremental(1, docs, nullptr, true, true, 32 * 1024, mode == 0 ? 1 : 4);
                samples[mode][round] = std::chrono::duration<double, std::milli>(
                    std::chrono::steady_clock::now() - start).count();
            }
        }
        for (auto& timings : samples) std::sort(timings.begin(), timings.end());
        std::cout << std::format("  Search index cold build (3 paired runs): 1 worker={:.2f} ms | 4 workers={:.2f} ms | {:.2f}x\n",
                                 samples[0][1], samples[1][1], samples[0][1] / samples[1][1]);
    }

    // 5. LSM bounded compaction trigger (>6 live segments by editing 7 distinct docs across generations)
    contracts::PublicSearchEngine prev_eng = std::move(eng2);
    auto cur_docs = docs2;
    bool saw_compaction = false;
    for (int g = 3; g <= 10; ++g) {
        const std::size_t target_idx = static_cast<std::size_t>(g);
        cur_docs[target_idx].revision = 2;
        cur_docs[target_idx].title = std::format("Compaction Edited Doc Gen {}", g);
        contracts::PublicSearchEngine next_eng;
        next_eng.build_incremental(g, cur_docs, &prev_eng, false, false);
        if (next_eng.build_stats().segment_count == 1) saw_compaction = true;
        prev_eng = std::move(next_eng);
    }
    check(saw_compaction, "LSM bounded physical compaction coalesces segments back to 1");
    auto after_compact = prev_eng.search_page("hypernova", std::nullopt, std::nullopt, false, 0, 10);
    check(after_compact.total_matches == 1 && after_compact.page_hits[0].article_id == 1501,
          "Post-compaction search accuracy preserved");

    std::cout << "  [PASS] Block-Max WAND (1500 docs), LSM Incremental + Compaction, FSPT v4 Delta & Disk-Spooled Wide Search\n";
}

void test_filtered_list_frame_cache() {
    using Cache = server::FilteredListFrameCache;
    Cache before;
    Cache after;
    const Cache::Key key{"archive|popular|fixture|0|0", 0, 20, {}, {}};
    bool admit = false;
    check(!before.lookup(key, admit) && !admit, "single list query does not populate the cache");
    check(!before.lookup(key, admit) && admit, "repeat list query may populate the cache");
    const auto frame = before.add(key, {1});
    check(before.lookup(key, admit) == frame, "cached list frame shares ownership");
    auto other = key;
    other.offset = 20;
    check(!before.lookup(other, admit), "different list offset misses");
    other = key;
    other.size = 10;
    check(!before.lookup(other, admit), "different page size misses");
    other = key;
    other.scope = "archive|popular|other|0|0";
    check(!before.lookup(other, admit), "different filter misses");
    check(!after.lookup(key, admit) && !admit, "rebuilt snapshot starts with an empty list cache");
    check(before.lookup(key, admit) == frame, "in-flight old snapshot retains its own frame");
    std::cout << "  [PASS] Filtered list reuse, exact keys and snapshot isolation\n";
}

void test_tiered_caches_and_projections() {
    // 1. ColdArticleCache LRU + SingleFlight dedup
    server::ColdArticleCache cold(1024 * 1024);
    std::atomic<int> render_calls{0};
    {
        std::vector<std::jthread> ths;
        for (int i = 0; i < 8; ++i) {
            ths.emplace_back([&]() {
                auto art = cold.get_or_render(42, server::ArticleArtifactFormat::Aeds, [&]() {
                    render_calls.fetch_add(1, std::memory_order_relaxed);
                    std::this_thread::sleep_for(std::chrono::milliseconds(15));
                    auto a = std::make_shared<server::PublishedArticleArtifact>();
                    a->detail_aeds = {1, 2, 3, 4};
                    return a;
                });
                check(art && art->detail_aeds.size() == 4, "ColdArticleCache returned artifact");
            });
        }
    }
    check(render_calls.load() == 1, "ColdArticleCache SingleFlight collapsed 8 threads to 1 render");
    using Format = server::ArticleArtifactFormat;
    check(!cold.try_get_nonblocking(42, Format::Html), "AEDS hit does not populate the HTML entry");
    std::binary_semaphore aeds_started(0), release_aeds(0);
    std::jthread aeds([&] {
        (void)cold.get_or_render(43, Format::Aeds, [&] {
            aeds_started.release();
            release_aeds.acquire();
            auto result = std::make_shared<server::PublishedArticleArtifact>();
            result->detail_aeds = {1};
            return result;
        });
    });
    aeds_started.acquire();
    std::promise<bool> html_ready;
    auto html_result = html_ready.get_future();
    std::jthread html([&] {
        auto out = cold.get_or_render(43, Format::Html, [] {
            auto result = std::make_shared<server::PublishedArticleArtifact>();
            result->page_html = {2};
            return result;
        });
        html_ready.set_value(out && out->page_html == std::vector<std::uint8_t>{2});
    });
    const bool html_finished_independently = html_result.wait_for(std::chrono::seconds(2)) == std::future_status::ready;
    release_aeds.release();
    aeds.join();
    html.join();
    check(html_finished_independently && html_result.get() &&
          cold.try_get_nonblocking(43, Format::Aeds) && cold.try_get_nonblocking(43, Format::Html),
          "Cold HTML can finish while same-article AEDS is in flight; both are cached independently");


    // A render failure is not cached, and a subsequent attempt can publish normally.
    bool saw_render_failure = false;
    try {
        (void)cold.get_or_render(44, Format::Html, []() -> std::shared_ptr<const server::PublishedArticleArtifact> {
            throw std::runtime_error("cold fixture render failed");
        });
    } catch (const std::runtime_error& err) {
        saw_render_failure = std::string_view(err.what()) == "cold fixture render failed";
    }
    check(saw_render_failure && !cold.try_get_nonblocking(44, Format::Html),
          "Cold render failure reaches its caller without caching a result");

    server::ColdArticleCache tiny(1024 * 1024); // 64 KiB per shard
    auto render_sized = [](std::size_t bytes) {
        auto result = std::make_shared<server::PublishedArticleArtifact>();
        result->page_html.resize(bytes);
        return result;
    };
    auto first = tiny.get_or_render(44, Format::Html, [&] { return render_sized(20 * 1024); });
    (void)tiny.get_or_render(60, Format::Html, [&] { return render_sized(20 * 1024); });
    auto pinned = tiny.get_or_render(76, Format::Html, [&] { return render_sized(20 * 1024); });
    auto uncached = tiny.get_or_render(92, Format::Html, [&] { return render_sized(64 * 1024); });
    check(uncached && !tiny.try_get_nonblocking(92, Format::Html) &&
          tiny.try_get_nonblocking(44, Format::Html) == first,
          "Oversized cold render is served without clearing the shard");
    auto newest = tiny.get_or_render(108, Format::Html, [&] { return render_sized(40 * 1024); });
    check(newest && tiny.try_get_nonblocking(108, Format::Html) == newest &&
          !tiny.try_get_nonblocking(44, Format::Html) && !tiny.try_get_nonblocking(60, Format::Html) &&
          tiny.try_get_nonblocking(76, Format::Html) == pinned && first->page_html.size() == 20 * 1024,
          "Cold eviction honors the shard byte cap while existing response owners retain their buffers");

    const auto retried = cold.get_or_render(44, Format::Html, [&] { return render_sized(4); });
    check(retried && cold.try_get_nonblocking(44, Format::Html) == retried,
          "A failed cold render can be retried and cached");


    // 2. RelatedReadingLru bounded eviction (MaxEntries = 256)
    server::RelatedReadingLru rlru;
    for (int i = 1; i <= 300; ++i) {
        rlru.put(i, std::make_shared<std::vector<std::uint8_t>>(16, static_cast<std::uint8_t>(i & 0xFF)));
    }
    check(rlru.get(1) == nullptr, "RelatedReadingLru evicted oldest entry past 256 cap");
    check(rlru.get(300) != nullptr, "RelatedReadingLru retained newest entry");

    // 3. SessionProjection positive, negative, explicit digest & actor revocation
    server::SessionProjection sc;
    std::array<std::uint8_t, 32> d1{}, d2{}, d3{};
    d1[0] = 1; d2[0] = 2; d3[0] = 3;
    Uuid u1{}; u1.bytes[0] = 0xAA;
    server::AuthenticatedActor actor{};
    actor.uuid = u1;
    actor.handle_or_name = "alice";
    actor.expires_at_ms = unix_ms_now() + 60'000;
    actor.token_sha256 = d1;

    sc.store_positive(d1, actor, 15'000);
    auto r1 = sc.lookup(d1);
    check(r1.hit && r1.actor.has_value() && r1.actor->handle_or_name == "alice", "SessionProjection positive hit");

    sc.store_negative(d2, 5'000);
    auto r2 = sc.lookup(d2);
    check(r2.hit && !r2.actor.has_value(), "SessionProjection negative hit");

    sc.invalidate_digest(d1);
    check(!sc.lookup(d1).hit, "SessionProjection invalidate_digest immediate eviction");

    actor.token_sha256 = d3;
    sc.store_positive(d3, actor, 15'000);
    sc.invalidate_actor(u1, false);
    check(!sc.lookup(d3).hit, "SessionProjection invalidate_actor evicts all actor sessions");

    // 4. WebSocket shared pre-framed RFC 6455 binary frame builder
    auto ws_frame = http::WebSocketConnection::encode_binary_frame(wire::Aeds::empty_success_frame_view());
    check(ws_frame && ws_frame->size() == 2 + 20 && (*ws_frame)[0] == 0x82 && (*ws_frame)[1] == 20,
          "WebSocket encode_binary_frame RFC 6455 framing");

    std::cout << "  [PASS] Tiered ColdArticleCache SingleFlight, RelatedReadingLru, SessionProjection & Shared WS Frame\n";
}

void test_http_pipeline_router_gzip_and_live_reactor() {
    auto caps = server::SiteCapabilities{};
    std::string origin = std::format("{}://127.0.0.1:5080", "http");
    caps.public_origin = origin;
    caps.public_scheme = "http";
    caps.public_authority = "127.0.0.1:5080";
    caps.admin_enabled = true;
    caps.local_search_corpus = true;
    caps.wide_search_corpus = true;
    caps.public_hot_articles = true;

    auto kp = crypto::p256_generate_keypair();
    caps.current_signing_key_id = "k-2026";
    caps.integrity_keys.push_back(server::IntegrityKeyConfig{
        "k-2026",
        base64url_encode(kp.spki_der),
        "ECDSA_P256_SHA256",
        1,
        std::nullopt,
        std::nullopt,
        std::nullopt,
        std::nullopt,
    });

    pg::PgConnectionConfig dummy_pg;
    pg::InstanceLease lease(dummy_pg);
    pg::PgPool pool(dummy_pg, 4);
    server::Publications publications(caps, lease);

    auto snap = std::make_shared<server::PublicSnapshot>();
    snap->generation = 3;
    snap->generation_header = "3";
    snap->seo.title = "FsusBlog V3";
    snap->seo.base_url = origin;

    contracts::PublishedArticleRecord art;
    art.id = 1;
    art.revision = 2;
    art.revision_no = 2;
    art.published_generation = 10;
    art.publication_no = 1;
    art.views = 128;
    art.created_at_ms = 1730000000000LL;
    art.published_at_ms = 1730000000000LL;
    art.updated_at_ms = 1730000000000LL;
    art.category_id = 1;
    art.category_name = "系统架构";
    art.title = "FsusBlogV3 纯标准库 C++23 模块化特殊化引擎";
    art.summary = "零外部依赖下探 AEDS v2、InstanceLease 与 BM25 检索。";
    art.body_markdown = "## 核心设计\n\n采用 C++23 `export module` 与繁简折叠检索（軟體 / 软件）实现极致吞吐。\n"
                        "重复填充文本用于验证 Gzip 预压缩与动态压缩协商生效。FsusBlogV3 ZeroCopy AEDS2 Engine!\n"
                        "重复填充文本用于验证 Gzip 预压缩与动态压缩协商生效。FsusBlogV3 ZeroCopy AEDS2 Engine!\n"
                        "重复填充文本用于验证 Gzip 预压缩与动态压缩协商生效。FsusBlogV3 ZeroCopy AEDS2 Engine!\n";
    art.body_html = markdown::render_safe_html(art.body_markdown);
    art.tags.push_back({1, "C++23", "Modules"});

    snap->articles.push_back(art);
    snap->article_index_by_id[1] = 0;
    snap->categories.push_back({1, "系统架构", "", 1});
    snap->category_index_by_id[1] = 0;
    snap->tags.push_back({1, "C++23", "Modules"});
    snap->tag_counts.push_back(1);
    snap->tag_index_by_id[1] = 0;
    snap->tag_index_by_name["c++23"] = 0;

    auto art_blob = std::make_shared<server::PublishedArticleArtifact>();
    art_blob->detail_aeds = contracts::encode_article_detail_frame(snap->generation, art);
    art_blob->detail_aeds_gzip = zip::gzip_compress(art_blob->detail_aeds, 1);
    art_blob->page_html = std::vector<std::uint8_t>(art.body_html.begin(), art.body_html.end());
    art_blob->page_html_gzip = zip::gzip_compress(art_blob->page_html, 1);
    snap->prewarmed_articles[1] = art_blob;

    snap->preencoded_categories_aeds = contracts::encode_category_list_frame(snap->generation, snap->categories);
    snap->preencoded_tags_aeds = contracts::encode_tag_list_frame(snap->generation, snap->tags, snap->tag_counts);
    snap->preencoded_seo_aeds = contracts::encode_seo_config_frame(snap->seo);
    snap->preencoded_compliance_aeds = contracts::encode_compliance_config_frame(snap->compliance);
    snap->preencoded_hot_top10_aeds = contracts::encode_article_hot_frame(snap->generation, snap->articles);
    snap->preencoded_rss_xml = {'<', 'r', 's', 's', '/', '>'};
    snap->preencoded_atom_xml = {'<', 'f', 'e', 'e', 'd', '/', '>'};
    snap->preencoded_feed_json = {'{', '}'};
    snap->preencoded_sitemap_xml = {'<', 'u', '/', '>'};
    snap->preencoded_robots_txt = {'O', 'K'};
    snap->preencoded_manifest_json = {'{', '}'};
    snap->preencoded_index_shell_html = {'<', 'h', 't', 'm', 'l', '/', '>'};
    snap->search_engine.build(snap->generation, snap->articles, true, true);
    publications.store_snapshot(snap);

    server::InboxStreamHub hub;
    server::ServerRuntimeContext runtime{
        .capabilities = caps,
        .lease = lease,
        .pool = pool,
        .publications = publications,
        .inbox_hub = hub,
    };
    crypto::fill_random(runtime.cursor_key);
    crypto::fill_random(runtime.pow_hmac_key);

    http::Router router;
    server::map_public_and_media_endpoints(router, runtime);
    router.set_fallback([](const http::Request& req) {
        if (req.path.starts_with("/api/")) return http::Response::aeds_error(404, "Unknown API route.", {}, req.trace_id);
        return http::Response::text("Not found.", 404);
    });

    // Verify Radix Router nonblocking_fast_path classification & Work Pool offload
    check(router.is_nonblocking_fast_path(http::Method::Get, "/api/binary/article/1.aeds"),
          "Radix Router classifies ArticleDetail as nonblocking_fast_path");
    check(router.is_nonblocking_fast_path(http::Method::Get, "/api/v2/public/search-corpus"),
          "Radix Router classifies PublicSearchCorpus as nonblocking_fast_path");
    check(router.is_nonblocking_fast_path(http::Method::Get, "/api/binary/article/hot/10.aeds"),
          "Radix Router classifies PublicArticleHot as nonblocking_fast_path");
    check(!router.is_nonblocking_fast_path(http::Method::Get, "/api/v2/public/search.aeds"),
          "Radix Router offloads dynamic search to Work Thread Pool");
    check(!router.is_nonblocking_fast_path(http::Method::Post, "/api/v2/media/upload.aeds"),
          "Radix Router offloads media upload to Work Thread Pool");

    http::RequestPipelineConfig pcfg;
    pcfg.lease_is_current = []() { return true; };
    pcfg.public_origin_scheme = "http";
    pcfg.public_origin_authority = "127.0.0.1:5080";
    pcfg.admin_enabled = true;

    http::HttpServer srv(router, pcfg);

    auto dispatch = [&](http::Method m, std::string path, std::string query = {}, std::vector<http::HeaderPair> hdrs = {}) {
        http::Request req;
        req.method = m;
        req.raw_method = (m == http::Method::Get) ? "GET" : (m == http::Method::Head ? "HEAD" : "POST");
        req.scheme = "http";
        req.host = "127.0.0.1:5080";
        req.path = std::move(path);
        req.raw_query = std::move(query);
        req.peer_is_loopback = true;
        req.headers = std::move(hdrs);
        if (!req.raw_query.empty()) {
            std::string_view q = req.raw_query;
            while (!q.empty()) {
                auto amp = q.find('&');
                auto part = (amp == std::string_view::npos) ? q : q.substr(0, amp);
                auto eq = part.find('=');
                if (eq != std::string_view::npos) {
                    req.query_params.emplace_back(
                        http::url_decode(part.substr(0, eq)).value_or(""),
                        http::url_decode(part.substr(eq + 1)).value_or(""));
                }
                if (amp == std::string_view::npos) break;
                q.remove_prefix(amp + 1);
            }
        }
        return srv.dispatch_through_pipeline(req);
    };

    // 1. ARD5 ArticleDetail (raw + precompressed gzip negotiation)
    auto r_det = dispatch(http::Method::Get, "/api/binary/article/1.aeds");
    check(r_det.status == 200 && !r_det.shared_body.empty(), "ARD5 zero-copy shared_body");
    auto det_pay = wire::Aeds::decode(r_det.shared_body, wire::FrameType::ArticleDetail);
    check(read_u32_le(det_pay.data()) == wire::layouts::ArticleDetailV5Magic, "ARD5 magic verified");

    auto r_det_gz = dispatch(http::Method::Get, "/api/binary/article/1.aeds", "", {{"Accept-Encoding", "br, gzip"}});
    check(r_det_gz.status == 200 && resp_header(r_det_gz, "Content-Encoding") == "gzip",
          "Precompressed Gzip negotiation on ArticleDetail");
    auto det_ungz = zip::gzip_decompress(resp_body_span(r_det_gz));
    check(det_ungz.has_value() && crypto::fixed_time_equals(*det_ungz, r_det.shared_body),
          "Precompressed Gzip body decompresses bit-exact to raw ARD5 frame");

    // 2. SC/TC Folding Search (cached zero-copy shared_body)
    auto r_v2 = dispatch(http::Method::Get, "/api/v2/public/search.aeds", "q=软件");
    check(r_v2.status == 200 && !r_v2.shared_body.empty(), "PublicSearchV2 200 zero-copy cached frame");
    auto sr = wire::Aeds::decode_record<wire::PublicSearchResult>(resp_body_span(r_v2));
    check(sr.total_count == 1 && sr.items.size() == 1 && sr.items[0].id == 1 && !sr.items[0].highlights.empty(),
          "BM25 SC/TC search + UTF-16 highlight verified");

    // 3. FSPK v4 Local Search Corpus + ETag + 304 + HEAD 204
    auto r_corp = dispatch(http::Method::Get, "/api/v2/public/search-corpus");
    check(r_corp.status == 200 && !r_corp.shared_body.empty(), "FSPK v4 corpus 200");
    auto corp_etag = resp_header(r_corp, "ETag");
    check(corp_etag.has_value() && !corp_etag->empty(), "FSPK v4 ETag present");
    auto r_304 = dispatch(http::Method::Get, "/api/v2/public/search-corpus", "", {{"If-None-Match", std::string(*corp_etag)}});
    check(r_304.status == 304, "FSPK v4 If-None-Match 304");
    auto r_head = dispatch(http::Method::Head, "/api/v2/public/search-corpus", "generation=3");
    check(r_head.status == 204, "FSPK v4 HEAD 204");

    // 4. Wide Search Corpus Manifest (33004), FHS2 v4 Shard & InstanceLease 503 Fence
    auto wman = snap->search_engine.wide_manifest_frame();
    auto wman_pay = wire::Aeds::decode(wman, wire::FrameType::PublicSearchWideManifest);
    check(wman_pay.size() >= wire::layouts::SearchWideManifestHeaderSize, "Wide manifest 33004 frame valid");
    auto wpage0 = snap->search_engine.wide_shard_page(0);
    check(wpage0.has_value() && wpage0->size() >= wire::layouts::SearchShardHeaderSize, "Wide shard page 0 present");
    check(read_u32_le(wpage0->data()) == wire::layouts::SearchPackageMagic &&
          read_u32_le(wpage0->data() + wire::layouts::SearchPackagePayloadOffset) == wire::layouts::SearchShardMagic,
          "Wide shard FSPK v4 + FHS2 v4 magic verified");
    check(to_lower_hex(crypto::Sha256::hash(*wpage0)) == snap->search_engine.wide_shard_page_sha256(0),
          "Wide shard SHA-256 verified");

    std::string wide_dig(snap->search_engine.wide_manifest_digest());
    auto r_wide_unleased = dispatch(http::Method::Get, "/api/v2/public/search-corpus/wide/v1/pages/1",
                                    std::format("generation=3&digest={}", wide_dig));
    check(r_wide_unleased.status == 503, "InstanceLease monotonic fence 503 verified");

    auto cfg_kv = pg::PgConnectionConfig::parse("Host=127.0.0.1;Port=5433;Database=fsus_v3;Username=app;Password=sec");
    check(cfg_kv.host == "127.0.0.1" && cfg_kv.port == 5433 && cfg_kv.database == "fsus_v3" && cfg_kv.username == "app",
          "PgConnectionConfig Npgsql parser verified");

    // 5. Security Guards: /legacy-media -> 404, Cross-origin POST -> 403
    auto r_leg = dispatch(http::Method::Get, "/legacy-media/test.png");
    check(r_leg.status == 404, "/legacy-media hard 404");
    std::string bad_orig = std::format("{}://evil.invalid", "https");
    auto r_csrf = dispatch(http::Method::Post, "/api/v2/media/upload.aeds", "", {{"Origin", bad_orig}});
    check(r_csrf.status == 403, "Cross-origin POST CSRF 403");

    // 6. Live TCP Loopback Reactor Test: Hybrid Fast-Path vs Work Thread Pool Isolation + Dynamic Gzip + sendfile
    http::Router live_router;
    std::string gzip_sample(4096, 'Z');
    live_router.add(http::Method::Get, "/fast", [gzip_sample](const http::Request&) {
        auto r = http::Response::text(gzip_sample, 200, "text/plain; charset=utf-8");
        r.allow_dynamic_gzip = true;
        return r;
    }, {http::RatePolicy::None, false, false, true});

    live_router.add(http::Method::Get, "/slow-blocking", [](const http::Request&) {
        std::this_thread::sleep_for(std::chrono::milliseconds(160));
        return http::Response::text("slow-ok", 200);
    }, {http::RatePolicy::None, false, false, false});

    // Progressive sendfile test backed by an unlinked temp file
    std::string sf_payload(128 * 1024, 'M');
    live_router.add(http::Method::Get, "/sendfile-test", [sf_payload](const http::Request&) {
        auto f = sys::FileFd::create_unlinked_temp();
        f.write_all(as_bytes(sf_payload));
        http::Response r;
        r.status = 200;
        r.content_type = "application/octet-stream";
        r.sendfile_fd = f.release();
        r.sendfile_offset = 0;
        r.sendfile_length = sf_payload.size();
        r.sendfile_burst_bytes = 64 * 1024;
        r.sendfile_pace_bytes_per_sec = 8 * 1024 * 1024;
        return r;
    }, {http::RatePolicy::None, false, false, true});

    http::RequestPipelineConfig live_cfg;
    live_cfg.lease_is_current = []() { return true; };
    live_cfg.work_threads = 4;

    http::HttpServer live_srv(live_router, live_cfg);
    // Use 1 I/O reactor thread intentionally to PROVE that a 160ms blocking route on the Work Pool
    // NEVER blocks inline fast-path requests on the single kqueue/epoll reactor!
    live_srv.bind_and_start("127.0.0.1", 0, 1);
    const std::uint16_t port = live_srv.bound_port();

    std::atomic<bool> slow_ok{false};
    std::jthread slow_client([&]() {
        auto res = http_loopback_request(port, "GET", "/slow-blocking");
        slow_ok.store(res.status == 200 && res.body.size() == 7, std::memory_order_release);
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(20));

    // Fire 10 inline fast-path requests with Accept-Encoding: gzip while /slow-blocking is sleeping!
    const auto t0 = monotonic_ns();
    for (int i = 0; i < 10; ++i) {
        auto res = http_loopback_request(port, "GET", "/fast", "Accept-Encoding: gzip\r\n");
        check(res.status == 200 && res.header("Content-Encoding") == "gzip", "Live TCP dynamic Gzip 200");
        auto ungz = zip::gzip_decompress(res.body);
        check(ungz.has_value() && ungz->size() == gzip_sample.size(), "Live TCP Gzip payload intact");
    }
    const double fast_ms = static_cast<double>(monotonic_ns() - t0) / 1'000'000.0;
    check(fast_ms < 100.0, "10 fast-path requests completed on 1 reactor thread while 160ms slow request ran on Work Pool");

    // Verify progressive sendfile over live TCP
    auto sf_res = http_loopback_request(port, "GET", "/sendfile-test");
    check(sf_res.status == 200 && sf_res.body.size() == sf_payload.size() && sf_res.body[0] == 'M' && sf_res.body.back() == 'M',
          "Live TCP progressive sendfile 128 KiB verified");

    slow_client.join();
    check(slow_ok.load(std::memory_order_acquire), "Slow work-pool request completed cleanly");
    auto stats = live_srv.stats();
    check(stats.fast_path_inline_total >= 11 && stats.worker_pool_total >= 1 && stats.gzip_responses_total >= 10,
          "StripedCounter HttpServer telemetry accurate");
    live_srv.stop();

    std::cout << std::format(
        "  [PASS] Radix Router, Hybrid Reactor/WorkPool Isolation ({:.1f} ms for 10 fast reqs during 160ms block), Gzip & Sendfile\n",
        fast_ms);
}

// Opt-in topology probe, not an absolute latency gate or a production load test.
void probe_cold_flight_worker_contention() {
    using namespace std::chrono_literals;
    using Format = server::ArticleArtifactFormat;
    constexpr auto format = Format::Aeds;
    constexpr std::size_t workers = 2;
    for (const int scenario : {0, 1, 2}) {
        const bool use_deferred = scenario != 0;
        const bool fail_render = scenario == 2;
        server::ColdArticleCache cold;
        std::binary_semaphore leader_started(0), release_render(0), unrelated_seen(0);
        std::counting_semaphore<2> cold_dispatched(0);
        std::promise<void> unrelated_started;
        auto unrelated_start = unrelated_started.get_future();
        std::atomic<int> renders{0};

        http::Router router;
        const http::RouteMetadata inline_probe{http::RatePolicy::None, false, false, true};
        router.add(http::Method::Get, "/cold", [&](const http::Request& req) {
            if (req.on_reactor_thread) return http::Response::defer_to_work_pool();
            cold_dispatched.release();
            server::ColdArticleCache::WaitRegistration wait;
            auto artifact = cold.get_or_render(7, format, [&] {
                if (renders.fetch_add(1) == 0) leader_started.release();
                if (!release_render.try_acquire_for(4s)) throw std::runtime_error("fixture leader not released");
                if (fail_render) throw std::runtime_error("injected cold render failure");
                auto result = std::make_shared<server::PublishedArticleArtifact>();
                result->detail_aeds = {1, 2, 3};
                return result;
            }, use_deferred && req.allow_deferred_response ? &wait : nullptr);
            if (!wait) return http::Response::aeds_shared(artifact, artifact->detail_aeds);
            http::Response pending;
            pending.deferred_registration = std::make_shared<http::Response::DeferredRegistration>(
                [wait = std::move(wait)](http::Response::DeferredReply reply) {
                    wait([reply = std::move(reply)](auto art, std::exception_ptr err) {
                        auto out = art ? http::Response::aeds_shared(art, art->detail_aeds) : http::Response{};
                        reply(std::move(out), err);
                    });
                });
            return pending;
        }, {http::RatePolicy::Query, false, false, true});
        router.add(http::Method::Get, "/admission", [](const http::Request&) {
            return http::Response::text("admitted", 200);
        }, {http::RatePolicy::Query, false, false, true});
        router.add(http::Method::Get, "/independent", [&](const http::Request& req) {
            if (req.on_reactor_thread) {
                unrelated_seen.release();
                return http::Response::defer_to_work_pool();
            }
            unrelated_started.set_value();
            return http::Response::text("independent", 200);
        }, inline_probe);
        router.add(http::Method::Get, "/inline", [](const http::Request&) {
            return http::Response::text("inline", 200);
        }, inline_probe);

        http::RequestPipelineConfig cfg;
        cfg.lease_is_current = [] { return true; };
        cfg.work_threads = workers;
        cfg.query_permits = 2;
        cfg.query_rate_per_sec = 1'000'000;
        http::HttpServer srv(router, cfg);
        srv.bind_and_start("127.0.0.1", 0, 1);
        const auto port = srv.bound_port();
        auto request = [port](std::string_view path) {
            return std::async(std::launch::async, [port, path] {
                return http_loopback_request(port, "GET", path);
            });
        };
        auto leader = request("/cold");
        check(leader_started.try_acquire_for(2s), "Cold fixture leader is running");
        auto follower = sys::BlockingSocket::connect_tcp("127.0.0.1", port, 5000);
        follower.write_all(as_bytes(std::format(
            "GET /cold HTTP/1.1\r\nHost: 127.0.0.1:{0}\r\n\r\n"
            "GET /inline HTTP/1.1\r\nHost: 127.0.0.1:{0}\r\nConnection: close\r\n\r\n",
            port)));
        check(cold_dispatched.try_acquire_for(2s) && cold_dispatched.try_acquire_for(2s),
              "Both requests for the same article have entered the worker pool");
        auto unrelated = request("/independent");
        check(unrelated_seen.try_acquire_for(2s), "Reactor saw independent request");
        // A reply from the same reactor puts us past the independent request's enqueue.
        const auto inline_response = http_loopback_request(port, "GET", "/inline");
        const bool started_before_release = unrelated_start.wait_for(use_deferred ? 2s : 150ms)
            == std::future_status::ready;
        const auto saturated = http_loopback_request(port, "GET", "/admission");
        release_render.release();
        const auto first = leader.get();
        const auto second = read_loopback_response(follower, "GET");
        const auto next = read_loopback_response(follower, "GET");
        check(first.status == (fail_render ? 500 : 200) && first.status == second.status && renders.load() == 1,
              "Cold flight rendered once and finalized for both clients including on error");
        check(fail_render || (first.body == std::vector<std::uint8_t>{1, 2, 3} && first.body == second.body),
              "Deferred request received identical response bytes");
        check(inline_response.status == 200 && unrelated.get().status == 200 &&
              next.status == 200 && next.body == std::vector<std::uint8_t>{'i', 'n', 'l', 'i', 'n', 'e'},
              "Inline request still responds and pipelined reply stays ordered after deferred reply");
        check(saturated.status == 503 && http_loopback_request(port, "GET", "/admission").status == 200,
              "Waiting followers count toward admission but the permit is released on completion");
        srv.stop();

        std::cout << std::format("  [cold-flight] workers={} followers={} render={}; independent started {} release\n",
                                 workers, use_deferred ? "deferred" : "blocking", fail_render ? "error" : "OK",
                                 started_before_release ? "before" : "after");
        check(started_before_release == use_deferred, "Deferred followers leave a thread for unrelated requests");
    }
}

// Pause four distinct renders and observe what happens to a fifth and to unrelated work.
void probe_distinct_cold_render_isolation() {
    using namespace std::chrono_literals;
    constexpr auto format = server::ArticleArtifactFormat::Aeds;
    for (const auto lane : {http::WorkerLane::General, http::WorkerLane::ColdArticle}) {
        const bool isolated = lane == http::WorkerLane::ColdArticle;
        server::ColdArticleCache cold;
        std::counting_semaphore<4> rendering(0), release_renders(0);
        std::binary_semaphore fifth_seen(0), fifth_on_worker(0);
        std::promise<void> independent_started;
        auto independent_start = independent_started.get_future();
        std::atomic<int> active{0}, peak{0};

        http::Router router;
        const http::RouteMetadata inline_probe{http::RatePolicy::None, false, false, true};
        router.add(http::Method::Get, "/cold/{id:int}", [&](const http::Request& req) {
            const auto id = req.route_i32("id").value();
            if (req.on_reactor_thread) {
                if (id == 5) fifth_seen.release();
                return http::Response::defer_to_work_pool(lane);
            }
            if (id == 5) fifth_on_worker.release();
            auto art = cold.get_or_render(id, format, [&] {
                const int n = active.fetch_add(1) + 1;
                int old = peak.load();
                while (old < n && !peak.compare_exchange_weak(old, n)) {}
                if (id <= 4) {
                    rendering.release();
                    if (!release_renders.try_acquire_for(5s)) throw std::runtime_error("fixture render not released");
                }
                auto out = std::make_shared<server::PublishedArticleArtifact>();
                out->detail_aeds = {static_cast<std::uint8_t>(id)};
                active.fetch_sub(1);
                return out;
            });
            return http::Response::aeds_shared(art, art->detail_aeds);
        }, inline_probe);
        router.add(http::Method::Get, "/independent", [&](const http::Request&) {
            independent_started.set_value();
            return http::Response::text("independent", 200);
        });
        router.add(http::Method::Get, "/inline", [](const http::Request&) {
            return http::Response::text("inline", 200);
        }, inline_probe);

        http::RequestPipelineConfig cfg;
        cfg.lease_is_current = [] { return true; };
        cfg.work_threads = 5;
        cfg.query_permits = 1; // Test one queued cold slot; fixture routes do not use query permits.
        http::HttpServer srv(router, cfg);
        srv.bind_and_start("127.0.0.1", 0, 1);
        const auto port = srv.bound_port();
        auto request = [port](std::string path) {
            return std::async(std::launch::async, [port, path = std::move(path)] {
                return http_loopback_request(port, "GET", path);
            });
        };

        std::vector<std::future<RawHttpResult>> first_four;
        for (int id = 1; id <= 4; ++id) {
            first_four.push_back(request(std::format("/cold/{}", id)));
            check(rendering.try_acquire_for(2s), "Cold lane starts each of the first four renders");
        }
        auto fifth = request("/cold/5");
        check(fifth_seen.try_acquire_for(2s), "Reactor sees fifth cold request");
        check(http_loopback_request(port, "GET", "/inline").status == 200, "Reactor advances past fifth enqueue");
        if (!isolated) check(fifth_on_worker.try_acquire_for(2s), "Control parks a general worker at the render cap");
        const int overflow = isolated ? http_loopback_request(port, "GET", "/cold/6").status : 0;
        auto independent = request("/independent");
        const bool ran_before_release = independent_start.wait_for(isolated ? 2s : 150ms) == std::future_status::ready;
        const bool fifth_was_queued = isolated && !fifth_on_worker.try_acquire();
        release_renders.release(4);

        for (std::size_t i = 0; i < first_four.size(); ++i) {
            const auto result = first_four[i].get();
            check(result.status == 200 && result.body == std::vector<std::uint8_t>{static_cast<std::uint8_t>(i + 1)},
                  "Each paused render returns the right article");
        }
        const auto next = fifth.get();
        check(next.status == 200 && next.body == std::vector<std::uint8_t>{5} && independent.get().status == 200,
              "Queued cold read and unrelated work both complete");
        check(ran_before_release == isolated && peak.load() == 4,
              "Dedicated lane leaves general workers available without increasing render concurrency");
        if (isolated) check(overflow == 503 && fifth_was_queued, "Dedicated lane bounds its queue and rejects overflow");
        srv.stop();
        std::cout << std::format("  [cold-lane] lane={} peak={} independent={} release; overflow={}\n",
                                 isolated ? "dedicated" : "general", peak.load(),
                                 ran_before_release ? "before" : "after", overflow);
    }
}

void test_fixed_huffman_packing_parity() {
    std::string input;
    for (int i = 0; i < 18; ++i) input += "abc abc abc 技术 1234567890 -- ";
    const std::array<std::string_view, 2> expected{
        "1f8b08000000000000034b4c4a5680e1675d0dcfe6ac5730343236313533b7b03450d0d5854b8e2a180d07a2d20300edb6476d52020000",
        "1f8b08000000000000034b4c4a5680e1675d0dcfe6ac5730343236313533b7b03450d0d5854b8e2a185540940200edb6476d52020000",
    };
    check(to_lower_hex(zip::gzip_compress(as_bytes(input), 1)) == expected[0] &&
          to_lower_hex(zip::gzip_compress(as_bytes(input), 6)) == expected[1],
          "Packed DEFLATE matches preserve the previous byte stream at both compression levels");

    // Reuse one thread's hash table across unrelated inputs and a sliding-window wrap.
    std::string other;
    for (unsigned i = 0; i < 3000; ++i) other += std::format("abc {:#08x} -- ", i * 2654435761u);
    const auto other_gzip = zip::gzip_compress(as_bytes(other), 1);
    const auto decoded = zip::gzip_decompress(other_gzip);
    check(decoded && std::ranges::equal(*decoded, as_bytes(other)) &&
          to_lower_hex(zip::gzip_compress(as_bytes(input), 1)) == expected[0] &&
          zip::gzip_compress(as_bytes(other), 1) == other_gzip,
          "DEFLATE dictionary generations remain independent across calls");
}

void test_aeds_crc16_fold_boundaries() {
    check(wire::Aeds::crc16(as_bytes("123456789")) == 0x4b37u, "AEDS CRC16 standard vector");
    auto reference = [](std::span<const std::uint8_t> bytes) {
        std::uint32_t crc = wire::header::CrcInitial;
        for (const auto byte : bytes) {
            crc ^= byte;
            for (int bit = 0; bit < 8; ++bit) {
                crc = (crc >> 1) ^ ((crc & 1) != 0 ? wire::header::CrcPolynomial : 0);
            }
        }
        return crc;
    };
    std::vector<std::uint8_t> input(65536 + 16);
    std::uint32_t random = 0x7654321u;
    for (auto& byte : input) {
        random = random * 1664525u + 1013904223u;
        byte = static_cast<std::uint8_t>(random >> 24);
    }
    for (std::size_t offset = 0; offset < 16; ++offset) {
        auto tail = std::span<const std::uint8_t>(input).subspan(offset);
        for (std::size_t len = 0; len <= 260; ++len) {
            check(wire::Aeds::crc16(tail.first(len)) == reference(tail.first(len)),
                  "AEDS CRC16 matches bitwise reference at vector and lane boundaries");
        }
        for (const std::size_t len : {511, 512, 513, 4093, 4096, 4099, 65536}) {
            check(wire::Aeds::crc16(tail.first(len)) == reference(tail.first(len)),
                  "AEDS CRC16 matches bitwise reference on large unaligned frames");
        }
    }
}

void test_utf8_ascii_prefix_boundaries() {
    constexpr std::array<std::uint8_t, 2> valid{0xC2, 0xA2}, invalid{0xC0, 0x80};
    static_assert(is_valid_utf8(valid) && !is_valid_utf8(invalid));
    const std::array samples{
        std::string_view("é"), std::string_view("中"), std::string_view("😀"),
        std::string_view("\xE0\x80\xAF"), std::string_view("\xED\xA0\x80"),
        std::string_view("\xF4\x90\x80\x80"), std::string_view("\x80"), std::string_view("\xF0\x9F"),
    };
    for (std::size_t alignment = 0; alignment < 16; ++alignment) {
        for (std::size_t prefix = 24; prefix <= 70; ++prefix) {
            for (const auto sample : samples) {
                std::string input(alignment + prefix, 'A');
                input += sample;
                for (std::size_t tail : {0, 73}) {
                    input.resize(alignment + prefix + sample.size() + tail, 'z');
                    auto bytes = as_bytes(std::string_view(input).substr(alignment));
                    check(is_valid_utf8(bytes) == detail::validate_utf8_scalar(bytes),
                          "UTF-8 prefix preserves multibyte and invalid-sequence results at unaligned boundaries");
                }
            }
        }
    }
}

void run_microbenchmarks() {
    std::cout << "\n--- FsusBlogV3 Low-Level Native Microbenchmarks ---\n";

    // 1. SHA-256 throughput (1 MiB x 16 = 16 MiB)
    std::vector<std::uint8_t> buf(1024 * 1024, 0x5Au);
    auto t0 = monotonic_ns();
    volatile std::uint8_t sink = 0;
    for (int i = 0; i < 16; ++i) {
        buf[0] = static_cast<std::uint8_t>(i);
        sink = static_cast<std::uint8_t>(sink ^ crypto::Sha256::hash(buf)[0]);
    }
    double sha_s = static_cast<double>(monotonic_ns() - t0) / 1e9;
    std::cout << std::format("  SHA-256 (HW/SW)             : {:8.1f} MB/s\n", 16.0 / sha_s);

    // 2. AES-256-GCM throughput (1 MiB x 8 = 8 MiB)
    std::array<std::uint8_t, 32> key{};
    std::array<std::uint8_t, 12> nonce{};
    std::array<std::uint8_t, 16> tag{};
    t0 = monotonic_ns();
    for (int i = 0; i < 8; ++i) {
        nonce[0] = static_cast<std::uint8_t>(i);
        auto ct = crypto::aes256_gcm_seal(key, nonce, buf, {}, tag);
        sink = static_cast<std::uint8_t>(sink ^ ct[0] ^ tag[0]);
    }
    double aes_s = static_cast<double>(monotonic_ns() - t0) / 1e9;
    std::cout << std::format("  AES-256-GCM (HW/SW)         : {:8.1f} MB/s\n", 8.0 / aes_s);

    // 3. CRC-32 throughput (1 MiB x 64 = 64 MiB; mutate input byte + volatile sink to prevent ThinLTO LICM/DCE!)
    t0 = monotonic_ns();
    volatile std::uint32_t crc_sink = 0;
    for (int i = 0; i < 64; ++i) {
        buf[0] = static_cast<std::uint8_t>(i);
        crc_sink = crc_sink ^ zip::crc32(buf);
    }
    double crc_s = static_cast<double>(monotonic_ns() - t0) / 1e9;
    std::cout << std::format("  CRC-32 (HW/Slice-8)         : {:8.1f} MB/s\n", 64.0 / crc_s);

    // 3b. DEFLATE level-1 throughput (16 KiB text x 256 = 4 MiB)
    std::string def_sample;
    def_sample.reserve(16384);
    while (def_sample.size() < 16384) {
        def_sample += "<h2>FsusBlogV3 Machine-Code Performance</h2><p>Pure C++23 named module reactor with zero external dependencies.</p>\n";
    }
    def_sample.resize(16384);
    t0 = monotonic_ns();
    for (int i = 0; i < 256; ++i) {
        def_sample[0] = static_cast<char>('A' + (i & 15));
        auto gz = zip::gzip_compress(as_bytes(def_sample), 1);
        sink = static_cast<std::uint8_t>(sink ^ gz.back());
    }
    double gz_s = static_cast<double>(monotonic_ns() - t0) / 1e9;
    std::cout << std::format("  Gzip Level-1 (16 KiB)       : {:8.1f} MB/s\n", 4.0 / gz_s);

    // 4. In-place AEDS encode_record latency (100,000 ops)
    wire::Draft draft{42, 7, "FsusBlogV3 Benchmark", "Short payload body for AEDS v2 framing.", true};
    t0 = monotonic_ns();
    for (int i = 0; i < 100000; ++i) {
        draft.id = 42 + i;
        auto f = wire::Aeds::encode_record(draft);
        sink = static_cast<std::uint8_t>(sink ^ f[15]);
    }
    double aeds_ns = static_cast<double>(monotonic_ns() - t0) / 100000.0;
    std::cout << std::format("  AEDS v2 In-Place Encode     : {:8.1f} ns/op\n", aeds_ns);

    // 5. Radix Trie Router lookup latency (200,000 lookups)
    http::Router r;
    auto dummy_h = [](const http::Request&) { return http::Response::aeds_empty_success(); };
    r.add(http::Method::Get, "/api/binary/articles.aeds", dummy_h);
    r.add(http::Method::Get, "/api/binary/article/{id:int}.aeds", dummy_h);
    r.add(http::Method::Get, "/api/v2/public/search.aeds", dummy_h);
    r.add(http::Method::Get, "/public-media/{articleId:int}/{publicationId:long}/{digest}", dummy_h);
    std::vector<std::pair<std::string, std::string>> params;
    t0 = monotonic_ns();
    for (int i = 0; i < 200000; ++i) {
        auto m = r.match(http::Method::Get, "/api/binary/article/12345.aeds", params);
        sink = static_cast<std::uint8_t>(sink ^ static_cast<std::uint8_t>(m.handler != nullptr));
    }
    double route_ns = static_cast<double>(monotonic_ns() - t0) / 200000.0;
    std::cout << std::format("  Radix Router Param Match    : {:8.1f} ns/op\n", route_ns);

    // 6. Block-Max WAND search latency & LSM incremental 1-doc rebuild on 1,500 docs
    std::vector<contracts::PublishedArticleRecord> docs(1500);
    for (std::size_t i = 0; i < docs.size(); ++i) {
        docs[i].id = static_cast<std::int32_t>(1500 - i);
        docs[i].revision = 1;
        docs[i].published_generation = docs[i].id;
        docs[i].published_at_ms = 1730000000000LL - static_cast<std::int64_t>(i) * 1000LL;
        docs[i].title = std::format("System Engine Architecture Article {}", i);
        docs[i].summary = "Native C++23 module search and storage engine performance notes.";
        docs[i].body_markdown = std::format("Detailed benchmark body {} for PostgreSQL wire and HTTP kqueue reactor.", i);
    }
    contracts::PublicSearchEngine e1;
    e1.build_incremental(1, docs, nullptr, false, false);
    t0 = monotonic_ns();
    for (int i = 0; i < 1000; ++i) {
        auto p = e1.search_page("engine reactor", std::nullopt, std::nullopt, false, 0, 10);
        sink ^= static_cast<std::uint8_t>(p.page_hits.size());
    }
    double wand_us = static_cast<double>(monotonic_ns() - t0) / (1000.0 * 1000.0);
    std::cout << std::format("  Block-Max WAND (1500 docs)  : {:8.1f} us/query\n", wand_us);

    docs[0].revision = 2;
    docs[0].title = "Updated System Engine Architecture Article 0";
    contracts::PublicSearchEngine e2;
    t0 = monotonic_ns();
    e2.build_incremental(2, docs, &e1, false, false);
    double lsm_ms = static_cast<double>(monotonic_ns() - t0) / 1e6;
    std::cout << std::format("  LSM 1-Doc Incremental Index : {:8.3f} ms (1500 docs, {} reused)\n",
                             lsm_ms, e2.build_stats().reused_docs);

    if (sink == 0xFF && crc_sink == 0xFFFFFFFFu) std::cout << "";
}

void test_v1_crypto_redis_js_lua() {
    // 1. Official RFC 9106 Section 5.3 Argon2id Test Vector!
    // p=4, T=32, m=32, t=3, v=19, pass=0x01*32, salt=0x02*16, secret=0x03*8, ad=0x04*12
    std::vector<std::uint8_t> pass(32, 0x01), salt(16, 0x02), secret(8, 0x03), ad(12, 0x04);
    v1_crypto::Argon2Params ap{.time_cost = 3, .memory_kib = 32, .parallelism = 4, .tag_len = 32};
    auto tag = v1_crypto::argon2id_hash(pass, salt, ap, secret, ad);
    check(to_lower_hex(tag) == "0d640df58d78766c08c037a34a8b53c9d01ef0452d75b65eb52520e96b01e659",
          "Argon2id matches official RFC 9106 Section 5.3 test vector byte-for-byte");

    // 2. RFC 9474 Blind RSA-PSS Roundtrip & Tamper Rejection
    auto rkp = v1_crypto::blind_rsa_generate_key(1024);
    auto msg = as_bytes("fsus.anonymous.comment.v5:credential-leaf:v1:epoch=1");
    auto bst = v1_crypto::blind_rsa_blind(rkp.pub, msg);
    check(bst.has_value(), "Blind RSA-PSS blind succeeded");
    auto bsig = v1_crypto::blind_rsa_sign(rkp, bst->blinded_msg);
    check(bsig.has_value(), "Blind RSA-PSS sign succeeded");
    auto sig = v1_crypto::blind_rsa_finalize(rkp.pub, *bst, *bsig);
    check(sig.has_value() && v1_crypto::blind_rsa_verify(rkp.pub, msg, *sig),
          "Blind RSA-PSS finalize & verify succeeded");
    check(!v1_crypto::blind_rsa_verify(rkp.pub, as_bytes("tampered-message"), *sig),
          "Blind RSA-PSS rejects tampered message");

    // 3. BN254 Optimal Ate Pairing Bilinearity + Real Groth16 Verification + Tamper Rejection
    auto g1 = v1_crypto::Bn254G1::generator();
    auto g2 = v1_crypto::Bn254G2::generator();
    check(g1.is_on_curve() && g2.is_on_curve(), "BN254 G1 & G2 generators on curve");

    auto s_a = v1_crypto::Bn254Scalar::from_u64(0x123456789abcdefULL);
    auto s_b = v1_crypto::Bn254Scalar::from_u64(0xfedcba987654321ULL);
    auto s_ab = v1_crypto::Bn254Scalar::mul(s_a, s_b);
    std::array<std::pair<v1_crypto::Bn254G1, v1_crypto::Bn254G2>, 2> bilin = {{
        {v1_crypto::Bn254G1::mul(g1, s_a), v1_crypto::Bn254G2::mul(g2, s_b)},
        {v1_crypto::Bn254G1::neg(v1_crypto::Bn254G1::mul(g1, s_ab)), g2},
    }};
    check(v1_crypto::bn254_pairing_check(bilin), "BN254 Optimal Ate pairing bilinearity e(aG1,bG2) == e(abG1,G2)");

    // Construct genuine Groth16 VK & valid Proof for 2 public inputs (x1=7, x2=13)
    auto alpha = v1_crypto::Bn254Scalar::from_u64(101);
    auto beta  = v1_crypto::Bn254Scalar::from_u64(203);
    auto delta = v1_crypto::Bn254Scalar::from_u64(307);
    auto k_g   = v1_crypto::Bn254Scalar::from_u64(19);
    auto gamma = v1_crypto::Bn254Scalar::mul(k_g, delta);
    auto ic0 = v1_crypto::Bn254Scalar::from_u64(11);
    auto ic1 = v1_crypto::Bn254Scalar::from_u64(23);
    auto ic2 = v1_crypto::Bn254Scalar::from_u64(37);
    auto x1  = v1_crypto::Bn254Scalar::from_u64(7);
    auto x2  = v1_crypto::Bn254Scalar::from_u64(13);
    auto r_p = v1_crypto::Bn254Scalar::from_u64(509);
    auto s_p = v1_crypto::Bn254Scalar::from_u64(613);

    auto vk_x_s = v1_crypto::Bn254Scalar::add(ic0, v1_crypto::Bn254Scalar::add(
        v1_crypto::Bn254Scalar::mul(ic1, x1), v1_crypto::Bn254Scalar::mul(ic2, x2)));
    // A = (alpha + r*delta)*G1, B = (beta + s*delta)*G2
    auto a_s = v1_crypto::Bn254Scalar::add(alpha, v1_crypto::Bn254Scalar::mul(r_p, delta));
    auto b_s = v1_crypto::Bn254Scalar::add(beta, v1_crypto::Bn254Scalar::mul(s_p, delta));
    // C = (s*alpha + r*beta + r*s*delta - vk_x_s * k_g) * G1
    auto pos_c = v1_crypto::Bn254Scalar::add(
        v1_crypto::Bn254Scalar::mul(s_p, alpha),
        v1_crypto::Bn254Scalar::add(
            v1_crypto::Bn254Scalar::mul(r_p, beta),
            v1_crypto::Bn254Scalar::mul(v1_crypto::Bn254Scalar::mul(r_p, s_p), delta)));
    auto neg_vk = v1_crypto::Bn254G1::neg(v1_crypto::Bn254G1::mul(g1, v1_crypto::Bn254Scalar::mul(vk_x_s, k_g)));
    auto c_pt = v1_crypto::Bn254G1::add(v1_crypto::Bn254G1::mul(g1, pos_c), neg_vk);

    v1_crypto::Groth16VerifyingKey vk{
        v1_crypto::Bn254G1::mul(g1, alpha),
        v1_crypto::Bn254G2::mul(g2, beta),
        v1_crypto::Bn254G2::mul(g2, gamma),
        v1_crypto::Bn254G2::mul(g2, delta),
        {v1_crypto::Bn254G1::mul(g1, ic0), v1_crypto::Bn254G1::mul(g1, ic1), v1_crypto::Bn254G1::mul(g1, ic2)},
    };
    v1_crypto::Groth16Proof proof{
        v1_crypto::Bn254G1::mul(g1, a_s),
        v1_crypto::Bn254G2::mul(g2, b_s),
        c_pt,
    };
    std::array<v1_crypto::Bn254Scalar, 2> pub_in = {x1, x2};
    check(v1_crypto::groth16_verify(vk, proof, pub_in), "BN254 Groth16 valid proof verifies");
    std::array<v1_crypto::Bn254Scalar, 2> bad_in = {x1, v1_crypto::Bn254Scalar::from_u64(14)};
    check(!v1_crypto::groth16_verify(vk, proof, bad_in), "BN254 Groth16 rejects tampered public input");

    // 4. RESP3 Wire Framing & TieredL2Cache
    std::array<std::string_view, 3> rcmd = {"SET", "k:1", "val"};
    auto enc = redis::RedisClient::encode_resp_array(rcmd);
    auto dec = redis::RedisClient::parse_resp_frame(enc);
    check(dec.has_value() && dec->first.kind == redis::RedisValue::Kind::Array && dec->first.arr_val.size() == 3 &&
          dec->first.arr_val[2].str_val == "val", "RESP3 array encode/decode roundtrip");
    auto dec_null = redis::RedisClient::parse_resp_frame("_\r\n");
    check(dec_null.has_value() && dec_null->first.is_null(), "RESP3 null parse");
    redis::TieredL2Cache l2(128, nullptr);
    l2.put("article:1", "cached-body", 60);
    check(l2.get("article:1") == "cached-body", "TieredL2Cache L1 hit");
    l2.invalidate("article:1", false);
    check(!l2.get("article:1").has_value(), "TieredL2Cache invalidate");

    // 5. Upgraded JS Engine (template literals, classic for, try/catch, ?., JSON, RegExp, Math)
    js::JsHookRequest jhr{
        .plugin_id = "v1-js-test",
        .source = R"(export default {
            id: "v1-js-test",
            hooks: {
                "comment.submit.before": (ctx) => {
                    let sum = 0;
                    for (let i = 1; i <= 5; i++) {
                        if (i === 3) continue;
                        sum += i;
                    }
                    let caught = "";
                    try { throw new Error("boom"); } catch (e) { caught = e.message; }
                    const rx = new RegExp("hello", "i");
                    const ok = rx.test(ctx.payload?.text ?? "");
                    return { msg: `sum=${Math.floor(sum)},ok=${ok},err=${caught}` };
                }
            }
        };)",
        .hook_name = "comment.submit.before",
        .payload_json = R"({"text":"Hello V3"})",
        .config_json = "{}",
        .capabilities = {},
        .timeout_ms = 100,
    };
    auto jr = js::run_v1_plugin_hook(jhr);
    check(jr.ok && jr.result_json.find("sum=12,ok=true,err=boom") != std::string::npos,
          "Upgraded JS template literals, classic for, try/catch, ?., RegExp & V1 hook");

    // 6. Pure-Std Sandboxed Lua 5.4 Runtime (closures, tables, metatables, loops, json, sandbox & quota!)
    check(lua::v1_plugin_hooks().size() == 29 && lua::v1_plugin_capabilities().size() == 17,
          "V1 29 hooks & 17 capabilities catalog");
    lua::LuaHookRequest lhr{
        .plugin_id = "v1-lua-test",
        .source = R"(
            local M = { hooks = {} }
            local base = { tag = "v3" }
            local mt = { __index = base }
            M.hooks["comment.submit.before"] = function(ctx)
                local t = setmetatable({ n = 0 }, mt)
                for i = 1, 4 do t.n = t.n + i end
                local cleaned = string.gsub(ctx.payload.body, "bad", "***")
                assert(os == nil and io == nil, "sandbox must hide os/io")
                return { body = cleaned .. ":" .. t.tag .. ":" .. tostring(t.n) }
            end
            return M
        )",
        .hook_name = "comment.submit.before",
        .payload_json = R"({"body":"no bad words"})",
        .config_json = "{}",
        .capabilities = {},
        .timeout_ms = 100,
    };
    auto lr = lua::run_lua_plugin_hook(lhr);
    check(lr.ok && lr.result_json.find("no *** words:v3:10") != std::string::npos,
          "Sandboxed Lua 5.4 metatable, gsub, loops, sandbox check & V1 hook");
    auto inf_res = lua::eval_sandboxed_lua("while true do end", 50);
    check(!inf_res.ok, "Lua 5.4 instruction/timeout quota halts infinite loops");

    std::cout << "  [PASS] RFC 9106 Argon2id, RFC 9474 Blind RSA-PSS, BN254 Pairing + Groth16, RESP3/L2, Upgraded JS & Sandboxed Lua 5.4\n";
}

// Fast buffered HTTP/1.1 Keep-Alive client for real tail-latency measurements (zero 1-byte read overhead)
class KeepAliveBenchClient {
public:
    KeepAliveBenchClient(std::uint16_t port) : port_(port), sock_(sys::BlockingSocket::connect_tcp("127.0.0.1", port, 5000)) {
        sock_.set_timeout_ms(5000);
        rx_.reserve(32768);
    }

    struct RespInfo {
        int status = 0;
        std::size_t body_len = 0;
        bool gzip = false;
        double latency_us = 0.0;
    };

    RespInfo get(std::string_view path, bool accept_gzip = true) {
        std::string req = std::format(
            "GET {} HTTP/1.1\r\nHost: 127.0.0.1:{}\r\nConnection: keep-alive\r\n{}\r\n",
            path, port_, accept_gzip ? "Accept-Encoding: gzip\r\n" : "");
        const std::int64_t t0 = monotonic_ns();
        sock_.write_all(as_bytes(req));

        std::size_t hdr_end = std::string::npos;
        while (true) {
            std::string_view cur(reinterpret_cast<const char*>(rx_.data() + rx_off_), rx_.size() - rx_off_);
            hdr_end = cur.find("\r\n\r\n");
            if (hdr_end != std::string_view::npos) break;
            refill();
        }

        std::string_view hdrs(reinterpret_cast<const char*>(rx_.data() + rx_off_), hdr_end);
        auto line_end = hdrs.find("\r\n");
        std::string_view sl = hdrs.substr(0, line_end);
        auto sp1 = sl.find(' ');
        auto sp2 = sl.find(' ', sp1 + 1);
        int status = 0;
        std::string_view code_sv = (sp2 == std::string_view::npos) ? sl.substr(sp1 + 1) : sl.substr(sp1 + 1, sp2 - sp1 - 1);
        (void)std::from_chars(code_sv.data(), code_sv.data() + code_sv.size(), status);

        std::size_t cl = 0;
        bool is_gz = false;
        std::size_t pos = line_end + 2;
        while (pos < hdrs.size()) {
            auto nl = hdrs.find("\r\n", pos);
            std::string_view line = (nl == std::string_view::npos) ? hdrs.substr(pos) : hdrs.substr(pos, nl - pos);
            if (auto col = line.find(':'); col != std::string_view::npos) {
                std::string_view k = line.substr(0, col);
                std::string_view v = line.substr(col + 1);
                while (!v.empty() && (v.front() == ' ' || v.front() == '\t')) v.remove_prefix(1);
                if (ascii_iequals(k, "Content-Length")) {
                    (void)std::from_chars(v.data(), v.data() + v.size(), cl);
                } else if (ascii_iequals(k, "Content-Encoding") && ascii_iequals(v, "gzip")) {
                    is_gz = true;
                }
            }
            if (nl == std::string_view::npos) break;
            pos = nl + 2;
        }

        const std::size_t total_need = hdr_end + 4 + cl;
        while (rx_.size() - rx_off_ < total_need) {
            refill();
        }
        rx_off_ += total_need;
        if (rx_off_ == rx_.size()) {
            rx_.clear();
            rx_off_ = 0;
        }
        const std::int64_t t1 = monotonic_ns();
        return RespInfo{status, cl, is_gz, static_cast<double>(t1 - t0) / 1000.0};
    }

private:
    void refill() {
        if (rx_off_ > 0 && rx_off_ > rx_.size() / 2) {
            rx_.erase(rx_.begin(), rx_.begin() + static_cast<std::ptrdiff_t>(rx_off_));
            rx_off_ = 0;
        }
        std::array<std::uint8_t, 16384> tmp{};
        std::size_t n = sock_.read_some(tmp);
        if (n == 0) throw std::runtime_error("KeepAliveBenchClient EOF");
        rx_.insert(rx_.end(), tmp.data(), tmp.data() + n);
    }

    std::uint16_t port_;
    sys::BlockingSocket sock_;
    std::vector<std::uint8_t> rx_;
    std::size_t rx_off_ = 0;
};

struct LatencySummary {
    std::size_t attempted = 0;
    std::size_t ok_200 = 0;
    std::size_t transient_503 = 0;
    std::size_t other_http_errors = 0;
    std::size_t timeouts = 0;
    std::size_t transport_errors = 0;
    double ok_rps = 0.0;
    // Percentiles computed EXCLUSIVELY over verified HTTP 200 OK responses (never mixed with 503/errors!)
    double ok_p50_us = 0.0;
    double ok_p95_us = 0.0;
    double ok_p99_us = 0.0;
    double ok_p999_us = 0.0;
    double ok_max_us = 0.0;

    [[nodiscard]] std::size_t total_failures() const noexcept {
        return transient_503 + other_http_errors + timeouts + transport_errors;
    }
    [[nodiscard]] double error_rate_pct() const noexcept {
        return attempted == 0 ? 0.0 : (100.0 * static_cast<double>(total_failures()) / static_cast<double>(attempted));
    }
    [[nodiscard]] double timeout_rate_pct() const noexcept {
        return attempted == 0 ? 0.0 : (100.0 * static_cast<double>(timeouts) / static_cast<double>(attempted));
    }
};

LatencySummary run_keepalive_probes(std::uint16_t port, std::string_view path, int num_clients, int reqs_per_client) {
    std::vector<std::vector<double>> per_client_ok_lats(static_cast<std::size_t>(num_clients));
    std::atomic<std::size_t> ok200{0}, t503{0}, other_http{0}, timeouts{0}, transport_err{0};
    const std::size_t total_attempted = static_cast<std::size_t>(num_clients) * static_cast<std::size_t>(reqs_per_client);
    const std::int64_t t0 = monotonic_ns();
    {
        std::vector<std::jthread> threads;
        threads.reserve(static_cast<std::size_t>(num_clients));
        for (int c = 0; c < num_clients; ++c) {
            threads.emplace_back([&, c]() {
                auto& ok_lats = per_client_ok_lats[static_cast<std::size_t>(c)];
                ok_lats.reserve(static_cast<std::size_t>(reqs_per_client));
                std::unique_ptr<KeepAliveBenchClient> cli;
                for (int i = 0; i < reqs_per_client; ++i) {
                    try {
                        if (!cli) cli = std::make_unique<KeepAliveBenchClient>(port);
                        auto r = cli->get(path, true);
                        if (r.status == 200) {
                            ok_lats.push_back(r.latency_us);
                            ok200.fetch_add(1, std::memory_order_relaxed);
                        } else if (r.status == 503) {
                            // Never mix 503 fast-fails into 200 OK latency samples!
                            t503.fetch_add(1, std::memory_order_relaxed);
                            cli.reset();
                        } else {
                            other_http.fetch_add(1, std::memory_order_relaxed);
                            cli.reset();
                        }
                    } catch (const std::exception& e) {
                        // Never silently swallow socket timeouts or connection errors!
                        std::string_view msg(e.what());
                        if (msg.find("timed out") != std::string_view::npos) {
                            timeouts.fetch_add(1, std::memory_order_relaxed);
                        } else {
                            transport_err.fetch_add(1, std::memory_order_relaxed);
                        }
                        cli.reset();
                    } catch (...) {
                        transport_err.fetch_add(1, std::memory_order_relaxed);
                        cli.reset();
                    }
                }
            });
        }
    }
    const double wall_s = std::max(1e-6, static_cast<double>(monotonic_ns() - t0) / 1e9);
    std::vector<double> ok_all;
    ok_all.reserve(ok200.load(std::memory_order_relaxed));
    for (auto& v : per_client_ok_lats) ok_all.insert(ok_all.end(), v.begin(), v.end());
    std::sort(ok_all.begin(), ok_all.end());
    auto pct = [&](double p) -> double {
        if (ok_all.empty()) return 0.0;
        std::size_t idx = std::min(ok_all.size() - 1, static_cast<std::size_t>(p * static_cast<double>(ok_all.size() - 1)));
        return ok_all[idx];
    };
    return LatencySummary{
        .attempted = total_attempted,
        .ok_200 = ok200.load(),
        .transient_503 = t503.load(),
        .other_http_errors = other_http.load(),
        .timeouts = timeouts.load(),
        .transport_errors = transport_err.load(),
        .ok_rps = static_cast<double>(ok_all.size()) / wall_s,
        .ok_p50_us = pct(0.50),
        .ok_p95_us = pct(0.95),
        .ok_p99_us = pct(0.99),
        .ok_p999_us = pct(0.999),
        .ok_max_us = ok_all.empty() ? 0.0 : ok_all.back(),
    };
}

void test_publication_reaper_lifetimes() {
    server::SiteCapabilities caps{};
    pg::InstanceLease lease(pg::PgConnectionConfig{});
    auto publisher = std::make_unique<server::Publications>(caps, lease);
    const auto test_thread = std::this_thread::get_id();
    std::promise<std::thread::id> reclaimed;
    auto reclaimed_future = reclaimed.get_future();
    auto disposable = std::shared_ptr<server::PublicSnapshot>(
        new server::PublicSnapshot, [&](auto* ptr) {
            delete ptr;
            reclaimed.set_value(std::this_thread::get_id());
        });

    publisher->store_snapshot(disposable);
    auto old = std::make_shared<server::PublicSnapshot>();
    old->generation = 41;
    publisher->store_snapshot(old);
    disposable.reset();
    check(reclaimed_future.wait_for(std::chrono::seconds(2)) == std::future_status::ready &&
          reclaimed_future.get() != test_thread, "Live publisher reclaims displaced snapshots off the caller thread");

    auto live = std::make_shared<server::PublicSnapshot>();
    live->generation = 42;
    publisher->store_snapshot(live);
    auto hot = std::make_shared<server::HotArticlesProjection>();
    hot->bound_snapshot = live;
    check(publisher->store_hot_if_current(hot), "Current hot ranking is accepted");

    auto superseded = std::make_shared<server::HotArticlesProjection>();
    superseded->generation = hot->generation;
    superseded->bound_snapshot = old;
    check(!publisher->store_hot_if_current(superseded) && publisher->current_hot().get() == hot.get(),
          "Old snapshot hot ranking cannot replace current ranking, even at the same generation number");
    std::weak_ptr<const server::PublicSnapshot> old_weak = old, live_weak = live;
    std::weak_ptr<const server::HotArticlesProjection> hot_weak = hot;

    std::promise<void> stopped;
    auto stopped_future = stopped.get_future();
    std::jthread closer([pub = std::move(publisher), &stopped]() mutable {
        pub.reset();
        stopped.set_value();
    });
    const bool stopped_without_readers = stopped_future.wait_for(std::chrono::seconds(2)) == std::future_status::ready;
    if (stopped_without_readers) {
        check(old->generation == 41 && live->generation == 42 && hot.use_count() == 1,
              "Outstanding snapshot and projection owners remain valid after publisher destruction");
    }
    // Release before joining so this regression also reports failure on the old code.
    old.reset();
    live.reset();
    hot.reset();
    closer.join();
    check(stopped_without_readers && old_weak.expired() && live_weak.expired() && hot_weak.expired(),
          "Publisher exits before outside readers release snapshots, without leaking ownership");
    std::cout << "  [PASS] Publication reaper keeps live off-thread reclamation and bounded shutdown\n";
}

void test_wait_free_striped_rcu() {
    struct TrackedGen {
        std::int64_t gen = 0;
        std::atomic<std::int64_t>* destroyed = nullptr;
        std::atomic<bool>* alive_flag = nullptr;
        TrackedGen(std::int64_t g, std::atomic<std::int64_t>* d, std::atomic<bool>* a) noexcept
            : gen(g), destroyed(d), alive_flag(a) {}
        TrackedGen(const TrackedGen&) = delete;
        TrackedGen& operator=(const TrackedGen&) = delete;
        ~TrackedGen() {
            if (alive_flag) alive_flag->store(false, std::memory_order_release);
            if (destroyed) destroyed->fetch_add(1, std::memory_order_relaxed);
        }
    };

    std::atomic<std::int64_t> destroyed{0};
    std::atomic<bool> gen1_alive{true};
    WaitFreeStripedRcu<TrackedGen> rcu;
    rcu.store(std::make_shared<TrackedGen>(1, &destroyed, &gen1_alive));

    // Thread 1 simulates a preempted/paused reader holding a ReadGuard on gen 1 for 25ms
    // while 500 rapid generations are published and 4 active readers execute wait-free reads!
    std::atomic<bool> guard_pinned{false};
    std::atomic<bool> release_guard{false};
    std::atomic<bool> paused_saw_live{false};
    std::jthread paused_reader([&]() {
        auto g = rcu.read_guard();
        guard_pinned.store(true, std::memory_order_release);
        while (!release_guard.load(std::memory_order_acquire)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        // Gen 1 MUST still be alive and readable while ReadGuard is held!
        paused_saw_live.store(g && g->gen == 1 && gen1_alive.load(std::memory_order_acquire), std::memory_order_release);
    });
    while (!guard_pinned.load(std::memory_order_acquire)) {
        std::this_thread::yield();
    }

    std::atomic<bool> stop_readers{false};
    std::atomic<std::uint64_t> active_reads{0};
    std::atomic<bool> invalid_gen{false};
    std::vector<std::jthread> readers;
    for (int t = 0; t < 4; ++t) {
        readers.emplace_back([&]() {
            std::int64_t last_seen = 0;
            while (!stop_readers.load(std::memory_order_acquire)) {
                auto sp = rcu.load();
                auto rg = rcu.read_guard();
                if (!sp || !rg || sp->gen < 1 || sp->gen > 501 || rg->gen < 1 || rg->gen > 501 || sp->gen < last_seen) {
                    invalid_gen.store(true, std::memory_order_release);
                    break;
                }
                last_seen = sp->gen;
                active_reads.fetch_add(2, std::memory_order_relaxed);
            }
        });
    }

    // Publish 500 rapid generations while paused_reader holds gen 1!
    for (std::int64_t g = 2; g <= 501; ++g) {
        rcu.store(std::make_shared<TrackedGen>(g, &destroyed, nullptr));
    }
    check(gen1_alive.load(std::memory_order_acquire),
          "WaitFreeStripedRcu: gen 1 MUST NOT be destroyed while paused ReadGuard is active");

    release_guard.store(true, std::memory_order_release);
    paused_reader.join();
    check(paused_saw_live.load(std::memory_order_acquire),
          "WaitFreeStripedRcu: paused reader observed intact gen 1 across 500 concurrent swaps");

    stop_readers.store(true, std::memory_order_release);
    readers.clear();
    check(!invalid_gen.load(std::memory_order_acquire) && active_reads.load() > 1000,
          "WaitFreeStripedRcu: 4 concurrent readers saw monotonic valid generations without blocking");

    rcu.try_reclaim_retired([](std::shared_ptr<const TrackedGen>) noexcept {});
    rcu.reset_all([](std::shared_ptr<const TrackedGen>) noexcept {});
    check(destroyed.load() == 501 && !gen1_alive.load(std::memory_order_acquire),
          "WaitFreeStripedRcu: all 501 generations reclaimed with zero memory leaks");
    std::cout << std::format(
        "  [PASS] Strictly Wait-Free Striped RCU (paused-reader safety across 500 swaps, {} concurrent reads, 501/501 reclaimed)\n",
        active_reads.load());
}

void test_adversarial_tail_latency_and_reactor_isolation() {
    auto build_snapshot = [](std::int64_t gen, std::size_t prewarm_cnt, std::size_t total_cnt) {
        auto snap = std::make_shared<server::PublicSnapshot>();
        snap->generation = gen;
        snap->generation_header = std::to_string(gen);
        snap->seo.title = "FsusBlog V3 Limit Bench";
        snap->web_template_html = "<!DOCTYPE html><html lang=\"en\"><head><title>Fsu's Blog</title></head>"
                                  "<body><!--fsus-public-content--></body></html>";
        snap->base_url = "http://127.0.0.1:5080";
        snap->cold_article_cache = std::make_unique<server::ColdArticleCache>(32 * 1024 * 1024);

        // Heavy ~12 KiB Markdown body for cold articles so on-demand rendering + gzip genuinely costs CPU
        std::string cold_md = "## Cold Article Stress Benchmark\n\n";
        for (int p = 0; p < 48; ++p) {
            cold_md += std::format(
                "### Section {} — Reactor Isolation Proof\n"
                "Paragraph {} verifying `ColdArticleCache` SingleFlight, Markdown HTML sanitization, "
                "and level-1 DEFLATE compression execute strictly off the kqueue/epoll event thread.\n\n"
                "```cpp\nint worker_step_{}(int x) {{ return x * 31 + {}; }}\n```\n\n", p, p, p, p);
        }

        snap->articles.resize(total_cnt);
        for (std::size_t i = 0; i < total_cnt; ++i) {
            auto& a = snap->articles[i];
            a.id = static_cast<std::int32_t>(i + 1);
            a.revision = gen;
            a.revision_no = static_cast<std::int32_t>(gen);
            a.published_generation = gen * 10000 + a.id;
            a.publication_no = 1;
            a.views = static_cast<std::int32_t>(total_cnt - i);
            a.created_at_ms = 1730000000000LL - static_cast<std::int64_t>(i) * 1000LL;
            a.published_at_ms = a.created_at_ms;
            a.updated_at_ms = a.created_at_ms;
            a.category_id = 1;
            a.category_name = "Systems";
            a.title = std::format("V3 Extreme Performance Article #{} (gen {})", a.id, gen);
            a.summary = "Zero-wait reactor fast-path with cooperative WorkPool offload and off-reactor snapshot reaper.";
            if (i < prewarm_cnt) {
                a.body_markdown = "## Hot Prewarmed\nFast inline zero-copy ARD5 frame with precompressed gzip.\n"
                                  "FsusBlogV3 specialized pure-std C++23 named-module reactor benchmark payload.\n";
                a.body_html = markdown::render_safe_html(a.body_markdown);
                auto art = std::make_shared<server::PublishedArticleArtifact>();
                art->detail_aeds = contracts::encode_article_detail_frame(gen, a);
                art->detail_aeds_gzip = zip::gzip_compress(art->detail_aeds, 1);
                art->page_html = std::vector<std::uint8_t>(a.body_html.begin(), a.body_html.end());
                art->page_html_gzip = zip::gzip_compress(art->page_html, 1);
                snap->prewarmed_articles[a.id] = std::move(art);
            } else {
                // Intentionally NOT in prewarmed_articles -> genuine COLD miss!
                a.body_markdown = cold_md;
            }
            snap->article_index_by_id[a.id] = i;
        }
        return snap;
    };

    server::SiteCapabilities caps{};
    caps.public_origin = "http://127.0.0.1:5080";
    caps.public_scheme = "http";
    caps.public_authority = "127.0.0.1:5080";
    caps.public_hot_articles = true;
    pg::PgConnectionConfig dummy_pg;
    pg::InstanceLease lease(dummy_pg);
    pg::PgPool pool(dummy_pg, 2);
    server::Publications pubs(caps, lease);
    pubs.store_snapshot(build_snapshot(1, 100, 1300));

    server::InboxStreamHub hub;
    server::ServerRuntimeContext rt{
        .capabilities = caps,
        .lease = lease,
        .pool = pool,
        .publications = pubs,
        .inbox_hub = hub,
    };
    crypto::fill_random(rt.cursor_key);
    crypto::fill_random(rt.pow_hmac_key);

    http::Router router;
    server::map_public_and_media_endpoints(router, rt);

    // Paced 128 KiB sendfile endpoint for slow-drain client testing
    std::string paced_buf(128 * 1024, 'P');
    router.add(http::Method::Get, "/paced-128k", [paced_buf](const http::Request&) {
        auto f = sys::FileFd::create_unlinked_temp();
        f.write_all(as_bytes(paced_buf));
        http::Response r;
        r.status = 200;
        r.content_type = "application/octet-stream";
        r.sendfile_fd = f.release();
        r.sendfile_offset = 0;
        r.sendfile_length = paced_buf.size();
        r.sendfile_burst_bytes = 16 * 1024;
        r.sendfile_pace_bytes_per_sec = 512 * 1024;
        return r;
    }, {http::RatePolicy::None, false, false, false});

    http::RequestPipelineConfig pcfg;
    pcfg.lease_is_current = []() { return true; };
    pcfg.query_rate_per_sec = 1'000'000;
    pcfg.query_permits = 512;
    pcfg.work_threads = 8;
    pcfg.header_read_timeout_ms = 250;
    pcfg.write_stall_timeout_ms = 500;
    pcfg.idle_keepalive_timeout_ms = 1500;
    pcfg.pre_route_shield = [](const http::Request& req) { return server::evaluate_v1_waf_shield(req); };

    // Both shipped article routes must select the isolated lane on real cache misses.
    http::HttpServer srv(router, pcfg);
    for (const auto path : {"/api/binary/article/1300.aeds", "/article/1300"}) {
        http::Request req;
        req.path = path;
        req.peer_is_loopback = true;
        req.remote_ip = "127.0.0.1";
        req.host = "127.0.0.1:5080";
        req.on_reactor_thread = true;
        check(srv.dispatch_through_pipeline(req).worker_lane == http::WorkerLane::ColdArticle,
              "Public article cold route selects the dedicated render lane");
    }
    // Pin a single reactor to exercise isolation from the worker lanes.
    srv.bind_and_start("127.0.0.1", 0, 1);
    const std::uint16_t port = srv.bound_port();

    std::cout << "\n--- Adversarial Single-Reactor (io_threads=1) Tail-Latency Verification ---\n";
    auto print_summary = [](std::string_view label, const LatencySummary& s, std::string_view extra = {}) {
        std::cout << std::format(
            "  {:<40}: {:7.0f} ok/s | ok={}/{} 503={} err={} to={} (fail={:.2f}%) | ok-P50={:5.1f}us P95={:5.1f}us P99={:6.1f}us P99.9={:6.1f}us Max={:6.1f}us{}\n",
            label, s.ok_rps, s.ok_200, s.attempted, s.transient_503, s.other_http_errors + s.transport_errors,
            s.timeouts, s.error_rate_pct(), s.ok_p50_us, s.ok_p95_us, s.ok_p99_us, s.ok_p999_us, s.ok_max_us, extra);
    };

    // Scenario A: Pure Hot Fast-Path Baseline (4 clients x 1000 = 4000 keep-alive reqs)
    auto s_base = run_keepalive_probes(port, "/api/binary/article/1.aeds", 4, 1000);
    auto st_a = srv.stats();
    print_summary("[A] Hot Baseline (1 IO, 4K reqs)", s_base);
    check(s_base.ok_200 == 4000 && s_base.total_failures() == 0 &&
          st_a.fast_path_deferred_total == 0 && st_a.fast_path_inline_total >= 4000,
          "Scenario A: 100% 200 OK (0 errors, 0 timeouts, 0 WorkPool deferral)");

    // Scenario B: Mixed cold HTML and AEDS requests over 600 articles on the same single reactor.
    std::atomic<bool> cold_stop{false};
    std::atomic<int> cold_ok{0}, cold_503{0}, cold_err{0}, cold_to{0};
    std::vector<std::jthread> cold_attackers;
    for (int t = 0; t < 8; ++t) {
        cold_attackers.emplace_back([&, t]() {
            std::unique_ptr<KeepAliveBenchClient> cli;
            int iter = 0;
            while (!cold_stop.load(std::memory_order_acquire)) {
                int cold_id = 101 + ((t * 75 + iter) % 600); // continuous fresh cold misses saturating WorkPool!
                ++iter;
                try {
                    if (!cli) cli = std::make_unique<KeepAliveBenchClient>(port);
                    // Keep #501 binary-only so the later HTML request tests an independent miss.
                    const auto path = cold_id % 2 == 0
                        ? std::format("/article/{}", cold_id)
                        : std::format("/api/binary/article/{}.aeds", cold_id);
                    auto res = cli->get(path, true);
                    if (res.status == 200) cold_ok.fetch_add(1, std::memory_order_relaxed);
                    else if (res.status == 503) { cold_503.fetch_add(1, std::memory_order_relaxed); cli.reset(); }
                    else { cold_err.fetch_add(1, std::memory_order_relaxed); cli.reset(); }
                } catch (const std::exception& e) {
                    if (std::string_view(e.what()).find("timed out") != std::string_view::npos) {
                        cold_to.fetch_add(1, std::memory_order_relaxed);
                    } else {
                        cold_err.fetch_add(1, std::memory_order_relaxed);
                    }
                    cli.reset();
                } catch (...) {
                    cold_err.fetch_add(1, std::memory_order_relaxed);
                    cli.reset();
                }
            }
        });
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(15));
    auto s_cold = run_keepalive_probes(port, "/api/binary/article/1.aeds", 4, 500);
    cold_stop.store(true, std::memory_order_release);
    cold_attackers.clear();
    auto st_b = srv.stats();
    print_summary("[B] Under 8T Cold Stampede (1 IO, 2K)", s_cold,
                  std::format(" [cold_ok={}, cold_err={}, cold_to={}, deferred={}]",
                              cold_ok.load(), cold_err.load() + cold_503.load(), cold_to.load(), st_b.fast_path_deferred_total));
    check(s_cold.ok_200 == 2000 && s_cold.total_failures() == 0,
          "Scenario B: 100% hot requests succeeded (0 503s, 0 errors, 0 timeouts) under cold stampede");
    check(cold_ok.load() > 0 && cold_err.load() == 0 && cold_to.load() == 0 && cold_503.load() == 0 && st_b.fast_path_deferred_total > 0,
          "Scenario B: cold-cache misses cooperatively offloaded to WorkPool with zero cold failures");
    check(s_cold.ok_p99_us < 2500.0,
          "Scenario B: single-reactor 200-OK P99 remained <2.5ms during 8-thread mixed cold HTML and AEDS work");

    // Verify a now-warmed cold article (501) hits ColdArticleCache::try_get_nonblocking INLINE on reactor!
    auto warm_chk_pre = http_loopback_request(port, "GET", "/api/binary/article/501.aeds", "Accept-Encoding: gzip\r\n");
    check(warm_chk_pre.status == 200, "Warm cold article 501 returns 200");
    auto st_before_warm = srv.stats();
    auto warm_chk = http_loopback_request(port, "GET", "/api/binary/article/501.aeds", "Accept-Encoding: gzip\r\n");
    auto st_after_warm = srv.stats();
    check(warm_chk.status == 200 &&
          st_after_warm.fast_path_inline_total > st_before_warm.fast_path_inline_total &&
          st_after_warm.fast_path_deferred_total == st_before_warm.fast_path_deferred_total,
          "Scenario B: warmed cold article 501 promoted to non-blocking inline reactor hit");

    {
        const auto snapshot = pubs.current();
        check(!snapshot->try_resolve_article_artifact_nonblocking(501, server::ArticleArtifactFormat::Html),
              "Cold binary HTTP requests did not build the HTML representation");
        const auto before_html = srv.stats();
        KeepAliveBenchClient html_client(port);
        const auto html = html_client.get("/article/501", true);
        const auto after_html = srv.stats();
        const auto cached_html = snapshot->try_resolve_article_artifact_nonblocking(501, server::ArticleArtifactFormat::Html);
        check(html.status == 200 && cached_html && !cached_html->page_html.empty() && cached_html->detail_aeds.empty() &&
              after_html.fast_path_deferred_total > before_html.fast_path_deferred_total,
              std::format("First cold HTML HTTP request caches only HTML: status={}, HTML bytes={}, AEDS bytes={}, deferrals delta={}",
                          html.status, cached_html ? cached_html->page_html.size() : 0,
                          cached_html ? cached_html->detail_aeds.size() : 0,
                          after_html.fast_path_deferred_total - before_html.fast_path_deferred_total));
    }

    if (sys::getenv_opt("FSUSBLOG_COLD_FIRST_HIT_PROBE") == "1") {
        // These IDs are above Scenario B's 101–700 range, and each is requested once.
        // Separate snapshots keep in-process measurements from warming HTTP entries.
        using Format = server::ArticleArtifactFormat;
        constexpr int sample_count = 48; // per format
        using Samples = std::array<std::vector<double>, 2>;
        auto report = [](std::string_view label, Samples& samples) {
            for (std::size_t i = 0; i < samples.size(); ++i) {
                auto& span = samples[i];
                check(span.size() == sample_count, "All first-hit latency samples collected");
                std::sort(span.begin(), span.end());
                std::cout << std::format("  [first-hit] {} {} n={} P50={:.1f}us P95={:.1f}us\n",
                    label, i == 0 ? "AEDS" : "HTML", span.size(), span[span.size() / 2],
                    span[(span.size() - 1) * 95 / 100]);
            }
        };
        Samples direct;
        const auto isolated = build_snapshot(1, 0, sample_count * 2);
        for (int j = 0; j < sample_count * 2; ++j) {
            const auto start = monotonic_ns();
            const auto out = isolated->resolve_article_artifact(j + 1, j % 2 ? Format::Html : Format::Aeds);
            direct[j % 2].push_back(static_cast<double>(monotonic_ns() - start) / 1000.0);
            check(out && (j % 2 ? !out->page_html.empty() : !out->detail_aeds.empty()),
                  "Direct cold probe produced requested representation");
        }
        report("direct", direct);

        auto http_first_hits = [&](int first_id, int client_count, std::string_view name) {
            std::vector<Samples> clients(static_cast<std::size_t>(client_count));
            std::vector<std::jthread> workers;
            std::atomic<int> next{0};
            std::atomic<int> errors{0};
            std::latch ready(client_count);
            std::latch start(1);
            for (int c = 0; c < client_count; ++c) {
                workers.emplace_back([&, c] {
                    std::unique_ptr<KeepAliveBenchClient> conn;
                    try {
                        conn = std::make_unique<KeepAliveBenchClient>(port);
                    } catch (...) {
                        errors.fetch_add(1, std::memory_order_relaxed);
                    }
                    ready.count_down();
                    start.wait();
                    if (!conn) return;
                    try {
                        for (;;) {
                            const int sample = next.fetch_add(1, std::memory_order_relaxed);
                            if (sample >= sample_count * 2) break;
                            const int id = first_id + sample;
                            const auto path = sample % 2 ? std::format("/article/{}", id) :
                                std::format("/api/binary/article/{}.aeds", id);
                            const auto reply = conn->get(path, true);
                            if (reply.status == 200 && reply.body_len != 0) {
                                clients[c][sample % 2].push_back(reply.latency_us);
                            } else {
                                errors.fetch_add(1, std::memory_order_relaxed);
                            }
                        }
                    } catch (...) {
                        errors.fetch_add(1, std::memory_order_relaxed);
                    }
                });
            }
            ready.wait();
            start.count_down();
            workers.clear();
            check(errors.load(std::memory_order_relaxed) == 0, "HTTP first-hit requests succeeded");
            Samples result;
            for (const auto& client : clients) {
                for (std::size_t i = 0; i < result.size(); ++i) {
                    result[i].insert(result[i].end(), client[i].begin(), client[i].end());
                }
            }
            report(name, result);
        };
        http_first_hits(701, 1, "HTTP 1 client");
        http_first_hits(801, 8, "HTTP 8 clients");
    }

    // Scenario C: Adversarial High-Frequency Live Snapshot Swaps (20 full swaps while probing 1 reactor!)
    std::vector<std::shared_ptr<server::PublicSnapshot>> prebuilt_snaps;
    for (std::int64_t g = 2; g <= 21; ++g) prebuilt_snaps.push_back(build_snapshot(g, 100, 1300));
    std::atomic<bool> swap_done{false};
    std::jthread swapper([&]() {
        for (auto& ns : prebuilt_snaps) {
            pubs.store_snapshot(std::move(ns));
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        swap_done.store(true, std::memory_order_release);
    });
    auto s_swap = run_keepalive_probes(port, "/api/binary/article/1.aeds", 4, 500);
    swapper.join();
    print_summary("[C] Under 20 Live Snapshot Swaps (1 IO)", s_swap);
    check(s_swap.other_http_errors == 0 && s_swap.timeouts == 0 && s_swap.transport_errors == 0 &&
          (s_swap.ok_200 + s_swap.transient_503) == 2000 && s_swap.ok_200 >= 1980 && s_swap.ok_p99_us < 2500.0,
          "Scenario C: live snapshot swaps had 0 transport/timeout errors, <1% transient flip-503, and ok-P99 <2.5ms");

    // Scenario D: Adversarial 32 Slowloris + 16 Slow-Drain Paced Clients on SAME 1 reactor!
    std::vector<sys::BlockingSocket> slowloris_socks;
    for (int i = 0; i < 32; ++i) {
        auto s = sys::BlockingSocket::connect_tcp("127.0.0.1", port, 2000);
        std::string partial = "GET /api/binary/article/1.aeds HTTP/1.1\r\nHost: 127.0.0.1\r\nX-Slow: 1\r\n"; // missing final \r\n!
        s.write_all(as_bytes(partial));
        slowloris_socks.push_back(std::move(s));
    }
    std::vector<sys::BlockingSocket> slow_drain_socks;
    for (int i = 0; i < 16; ++i) {
        auto s = sys::BlockingSocket::connect_tcp("127.0.0.1", port, 2000);
        std::string req = std::format("GET /paced-128k HTTP/1.1\r\nHost: 127.0.0.1:{}\r\nConnection: close\r\n\r\n", port);
        s.write_all(as_bytes(req));
        slow_drain_socks.push_back(std::move(s));
    }
    auto s_slow = run_keepalive_probes(port, "/api/binary/article/1.aeds", 4, 500);
    // Wait past 250ms header_read_timeout_ms so Slowloris eviction sweep executes
    std::this_thread::sleep_for(std::chrono::milliseconds(350));
    auto st_d = srv.stats();
    print_summary("[D] Under 32 Slowloris + 16 SlowDrain", s_slow,
                  std::format(" [evicted={}]", st_d.slow_clients_evicted_total));
    check(s_slow.ok_200 == 2000 && s_slow.total_failures() == 0 && s_slow.ok_p99_us < 2500.0,
          "Scenario D: 100% 200 OK (0 failures) and ok-P99 <2.5ms under 32 Slowloris + 16 slow-drain clients");
    check(st_d.slow_clients_evicted_total >= 32,
          "Scenario D: Slowloris connections automatically evicted by reactor timer sweep");

    slowloris_socks.clear();
    slow_drain_socks.clear();
    srv.stop();

    // Scenario E: Multi-Core Keep-Alive Peak Throughput (4 IO threads, 16 clients x 1000 = 16,000 reqs)
    http::HttpServer mc_srv(router, pcfg);
    mc_srv.bind_and_start("127.0.0.1", 0, 4);
    auto s_mc = run_keepalive_probes(mc_srv.bound_port(), "/api/binary/article/1.aeds", 16, 1000);
    print_summary("[E] Multi-Core Peak (4 IO, 16K reqs)", s_mc);
    check(s_mc.ok_200 == 16000 && s_mc.total_failures() == 0,
          "Scenario E: 16,000 multi-core keep-alive requests 100% 200 OK (0 errors, 0 timeouts)");
    mc_srv.stop();

    std::cout << "  [PASS] Adversarial Cold-Cache Stampede, Live Snapshot Swaps, Slowloris/SlowDrain Isolation & Peak Throughput\n";
}

void test_pg_incremental_message_reader() {
    using pg::wire_detail::MessageReader;
    using pg::wire_detail::MessageView;
    MessageReader rx;
    MessageView out;
    auto frame = [](char type, std::size_t size) {
        std::vector<std::uint8_t> bytes(5 + size);
        bytes[0] = static_cast<std::uint8_t>(type);
        write_u32_be(bytes.data() + 1, static_cast<std::uint32_t>(4 + size));
        for (std::size_t i = 0; i < size; ++i) bytes[5 + i] = static_cast<std::uint8_t>(i * 37);
        return bytes;
    };
    auto feed = [&](std::span<const std::uint8_t> bytes) {
        const auto space = rx.writable();
        check(bytes.size() <= space.size(), "Fragment fits offered PG buffer");
        std::ranges::copy(bytes, space.begin());
        rx.commit(bytes.size());
    };

    const auto small = frame('D', 9);
    check(!rx.take(out), "Empty PG decoder has no message");
    feed(std::span(small).first(2));
    check(!rx.take(out), "PG decoder retains a partial header");
    feed(std::span(small).subspan(2, 5));
    check(!rx.take(out) && rx.has_buffered(), "PG decoder retains a partial body");
    feed(std::span(small).subspan(7));
    check(rx.take(out) && out.type == 'D' && std::ranges::equal(out.body, std::span(small).subspan(5)),
          "Fragmented PostgreSQL message yields the exact body");
    check(!rx.has_buffered() && !rx.take(out), "PG message consumed exactly once");

    const auto empty = frame('I', 0);
    std::vector<std::uint8_t> pair(small);
    pair.insert(pair.end(), empty.begin(), empty.end());
    const auto* initial = rx.writable().data();
    feed(pair);
    check(rx.take(out) && out.body.data() == initial + 5, "Buffered PG row is borrowed without a copy");
    check(rx.take(out) && out.type == 'I' && out.body.empty() && !rx.has_buffered(),
          "Coalesced zero-body PG message preserves order");

    for (const auto size : {MessageReader::BufferCapacity, MessageReader::BufferCapacity + 77}) {
        const auto large = frame('D', size);
        std::size_t pos = 0;
        for (;;) {
            const bool ready = rx.take(out);
            if (ready) break;
            check(pos < large.size(), "A completed PG body never asks for extra bytes");
            const auto count = std::min({rx.writable().size(), large.size() - pos, std::size_t{4093}});
            check(count > 0, "PG decoder always offers progress on incomplete inputs");
            feed(std::span(large).subspan(pos, count));
            pos += count;
        }
        check(pos == large.size() && out.type == 'D' && std::ranges::equal(out.body, std::span(large).subspan(5)),
              "PG buffer compaction and overflow keep exact data");
        check(!rx.take(out), "PG overflow state resets after delivery");
        feed(empty);
        check(rx.take(out) && out.type == 'I' && !rx.has_buffered(), "PG decoder resumes with next message");
    }
}

void test_pg_wire_sbo_binary_arrays_and_rowview() {
    // 1. Verify 32-byte SBO PgParam performs ZERO heap allocations for scalars, UUIDs, SHA-256 digests, short text, and empty arrays
    auto p_bool = pg::PgParam::boolean(true);
    auto p_i16 = pg::PgParam::i16(-1234);
    auto p_i32 = pg::PgParam::i32(424242);
    auto p_i64 = pg::PgParam::i64(9'000'000'000'123LL);
    auto p_f64 = pg::PgParam::f64(3.1415926535);
    Uuid u{};
    for (std::size_t i = 0; i < 16; ++i) u.bytes[i] = static_cast<std::uint8_t>(0xA0 + i);
    auto p_uuid = pg::PgParam::uuid(u);
    auto p_ts = pg::PgParam::timestamptz_ms(1'730'000'000'500LL);
    std::array<std::uint8_t, 32> dig{};
    for (std::size_t i = 0; i < 32; ++i) dig[i] = static_cast<std::uint8_t>(i * 7);
    auto p_dig = pg::PgParam::bytea(dig);
    auto p_txt = pg::PgParam::text("hello-pg18-sbo");
    auto p_empty_arr = pg::PgParam::i32_array({});

    check(!p_bool.use_heap && p_bool.data_span().size() == 1 && p_bool.data_span()[0] == 1, "PgParam::boolean SBO");
    check(!p_i16.use_heap && p_i16.data_span().size() == 2, "PgParam::i16 SBO");
    check(!p_i32.use_heap && p_i32.data_span().size() == 4, "PgParam::i32 SBO");
    check(!p_i64.use_heap && p_i64.data_span().size() == 8, "PgParam::i64 SBO");
    check(!p_f64.use_heap && p_f64.data_span().size() == 8, "PgParam::f64 SBO");
    check(!p_uuid.use_heap && p_uuid.data_span().size() == 16, "PgParam::uuid SBO");
    check(!p_ts.use_heap && p_ts.data_span().size() == 8, "PgParam::timestamptz_ms SBO");
    check(!p_dig.use_heap && p_dig.data_span().size() == 32, "PgParam::bytea 32-byte SHA-256 digest fits inline SBO");
    check(!p_txt.use_heap && p_txt.data_span().size() == 14, "PgParam::text short SBO");
    check(!p_empty_arr.use_heap && p_empty_arr.is_binary && p_empty_arr.data_span().size() == 12, "PgParam empty binary array SBO");

    // 2. Verify native PostgreSQL binary array encode -> PgCell binary decode roundtrip
    std::array<std::int32_t, 4> i32s = {-7, 0, 42, 1'000'001};
    auto pa32 = pg::PgParam::i32_array(i32s);
    check(pa32.is_binary && pa32.type_oid == pg::oid::Int4Array, "PgParam::i32_array binary wire");
    pg::PgCell c32;
    c32.type_oid = pg::oid::Int4Array;
    c32.is_binary = true;
    c32.assign_bytes(pa32.data_span().data(), pa32.data_span().size());
    auto dec32 = c32.as_i32_array();
    check(dec32.size() == 4 && dec32[0] == -7 && dec32[2] == 42 && dec32[3] == 1'000'001, "PgCell binary int4[] decode");
    check(c32.as_str() == "{-7,0,42,1000001}", "PgCell binary int4[] as_str fallback");

    std::array<std::int64_t, 3> i64s = {-9'000'000'000LL, 0LL, 9'000'000'000LL};
    auto pa64 = pg::PgParam::i64_array(i64s);
    pg::PgCell c64;
    c64.type_oid = pg::oid::Int8Array;
    c64.is_binary = true;
    c64.assign_bytes(pa64.data_span().data(), pa64.data_span().size());
    auto dec64 = c64.as_i64_array();
    check(dec64.size() == 3 && dec64[0] == -9'000'000'000LL && dec64[2] == 9'000'000'000LL, "PgCell binary int8[] decode");

    std::array<std::string, 3> txts = {"alpha", "beta,with,commas", "gamma\"quote"};
    auto patxt = pg::PgParam::text_array(txts);
    pg::PgCell ctxt;
    ctxt.type_oid = pg::oid::TextArray;
    ctxt.is_binary = true;
    ctxt.assign_bytes(patxt.data_span().data(), patxt.data_span().size());
    auto dectxt = ctxt.as_text_array();
    check(dectxt.size() == 3 && dectxt[0] == "alpha" && dectxt[1] == "beta,with,commas" && dectxt[2] == "gamma\"quote",
          "PgCell binary text[] decode preserves commas and quotes without escaping");

    // 3. Verify zero-copy PgRowView direct decoding over wire buffers
    std::array<pg::PgRowView::CellSlice, 6> slices = {{
        {p_bool.data_span().data(), p_bool.data_span().size(), pg::oid::Bool, false, true},
        {p_i32.data_span().data(), p_i32.data_span().size(), pg::oid::Int4, false, true},
        {p_i64.data_span().data(), p_i64.data_span().size(), pg::oid::Int8, false, true},
        {p_uuid.data_span().data(), p_uuid.data_span().size(), pg::oid::Uuid, false, true},
        {p_ts.data_span().data(), p_ts.data_span().size(), pg::oid::Timestamptz, false, true},
        {p_txt.data_span().data(), p_txt.data_span().size(), pg::oid::Text, false, false},
    }};
    pg::PgRowView rv(slices.data(), slices.size());
    auto [ub, ui32, ui64, uu, uts, usv] = rv.unpack<bool, std::int32_t, std::int64_t, Uuid, pg::PgUnixMs, std::string_view>();
    check(ub == true && ui32 == 424242 && ui64 == 9'000'000'000'123LL &&
          uu == u && uts == 1'730'000'000'500LL && usv == "hello-pg18-sbo",
          "PgRowView zero-copy unpack<> binary + text field decoding");

    // 4. Verify C++23 generic helpers: parse_int, SignedCursor, json::obj/assign_if
    check(parse_int<std::int32_t>("42", true) == 42 && !parse_int<std::int32_t>("042", true).has_value() &&
          !parse_int<std::int32_t>("+1", true).has_value() && parse_int<std::int64_t>("-99", true) == -99,
          "parse_int strict mode semantics");
    std::array<std::uint8_t, 32> ckey{};
    ckey[0] = 0x5A; ckey[31] = 0xA5;
    using TestCur = crypto::SignedCursor<16, std::int64_t, std::int32_t>;
    std::string ctok = TestCur::encode_scoped(ckey, "home|latest", std::int64_t{77}, 20);
    auto cdec = TestCur::decode_scoped(ckey, ctok, "home|latest");
    check(cdec.has_value() && std::get<0>(*cdec) == 77 && std::get<1>(*cdec) == 20 &&
          !TestCur::decode_scoped(ckey, ctok, "wrong").has_value(),
          "SignedCursor encode_scoped / decode_scoped tamper & scope check");
    auto jobj = json::obj("name", "fsus", "n", 7, "ok", true);
    std::string jname; std::int32_t jn = 0; bool jok = false;
    jobj.assign_if("name", jname, true); jobj.assign_if("n", jn); jobj.assign_if("ok", jok);
    check(jname == "fsus" && jn == 7 && jok && jobj.str_or("missing", "def") == "def",
          "json::obj / assign_if / str_or verified");

    std::cout << "  [PASS] PostgreSQL v3 Wire 32B-SBO, Native Binary Arrays & Zero-Copy PgRowView\n";
}

void test_lock_free_primitives_and_hot_paths() {
    // 1. LockFreeMpscQueue: 8 producers x 50,000 items = 400,000 concurrent FIFO handoffs + move-only destruction
    {
        struct Msg {
            std::uint32_t producer = 0;
            std::uint32_t seq = 0;
            std::unique_ptr<std::uint64_t> payload;
        };
        constexpr std::uint32_t kProducers = 8;
        constexpr std::uint32_t kPerProducer = 50000;
        LockFreeMpscQueue<Msg> q;
        std::atomic<std::uint32_t> done_producers{0};
        std::vector<std::jthread> producers;
        producers.reserve(kProducers);
        for (std::uint32_t p = 0; p < kProducers; ++p) {
            producers.emplace_back([&, p]() {
                for (std::uint32_t s = 0; s < kPerProducer; ++s) {
                    q.emplace(p, s, std::make_unique<std::uint64_t>((std::uint64_t{p} << 32) | s));
                }
                done_producers.fetch_add(1, std::memory_order_release);
            });
        }
        std::array<std::uint32_t, kProducers> next_expected{};
        std::uint64_t total_received = 0;
        while (total_received < static_cast<std::uint64_t>(kProducers) * kPerProducer) {
            std::size_t n = q.has_ready() ? q.try_drain([&](Msg& m) {
                check(m.producer < kProducers, "MPSC producer id in range");
                check(m.seq == next_expected[m.producer], "MPSC preserves per-producer strict FIFO order");
                check(m.payload && *m.payload == ((std::uint64_t{m.producer} << 32) | m.seq), "MPSC move-only payload intact");
                ++next_expected[m.producer];
                ++total_received;
            }) : 0;
            if (n == 0) std::this_thread::yield();
        }
        producers.clear();
        check(!q.has_ready() && q.empty_approx(), "MPSC queue empty after full drain");
        // Verify destructor safely destroys remaining move-only items
        std::atomic<int> destroyed{0};
        struct Tracked {
            std::atomic<int>* d = nullptr;
            Tracked(std::atomic<int>* p) : d(p) {}
            Tracked(Tracked&& o) noexcept : d(std::exchange(o.d, nullptr)) {}
            ~Tracked() { if (d) d->fetch_add(1, std::memory_order_relaxed); }
        };
        {
            LockFreeMpscQueue<Tracked> dq;
            for (int i = 0; i < 16; ++i) dq.emplace(&destroyed);
        }
        check(destroyed.load() == 16, "MPSC destructor cleanly destroys unread items");
    }

    // 2. Compact WaitFreeStripedRcu<T, 16, 16> concurrent swap & reclamation
    {
        struct Box {
            int gen = 0;
            std::atomic<int>* reclaimed = nullptr;
            Box(int g, std::atomic<int>* r) noexcept : gen(g), reclaimed(r) {}
            Box(const Box&) = delete;
            Box& operator=(const Box&) = delete;
            ~Box() { if (reclaimed) reclaimed->fetch_add(1, std::memory_order_relaxed); }
        };
        std::atomic<int> reclaimed{0};
        WaitFreeStripedRcu<Box, 16, 16> rcu;
        rcu.store(std::make_shared<Box>(0, &reclaimed));
        std::atomic<bool> stop{false};
        std::atomic<std::uint64_t> reads{0};
        std::vector<std::jthread> readers;
        for (int t = 0; t < 6; ++t) {
            readers.emplace_back([&]() {
                int last = 0;
                while (!stop.load(std::memory_order_acquire)) {
                    auto g = rcu.read_guard();
                    check(g && g->gen >= last, "Compact RCU monotonic visibility");
                    last = g->gen;
                    reads.fetch_add(1, std::memory_order_relaxed);
                }
            });
        }
        for (int i = 1; i <= 250; ++i) {
            rcu.store(std::make_shared<Box>(i, &reclaimed));
        }
        stop.store(true, std::memory_order_release);
        readers.clear();
        rcu.reset_all([](std::shared_ptr<const Box>) noexcept {});
        check(reads.load() > 0 && reclaimed.load() == 251, "Compact WaitFreeStripedRcu reclaimed all 251 generations");
    }

    // 3. Lock-free SiteTrafficAggregator: 8 threads x 20,000 hits across static + dynamic regions
    {
        server::SiteTrafficAggregator agg;
        const std::size_t idx_us = agg.register_region("US");
        const std::size_t idx_jp = agg.register_region("JP");
        const std::size_t idx_cn = agg.register_region("CN");
        check(idx_us > 0 && idx_jp > 0 && idx_cn > 0 && idx_us != idx_jp && idx_jp != idx_cn,
              "SiteTrafficAggregator distinct region slots");
        check(agg.register_region("US") == idx_us, "SiteTrafficAggregator idempotent region registration");
        check(agg.register_region("unknown") == 0, "SiteTrafficAggregator reserves slot 0 for unknown");

        constexpr int kThreads = 8;
        constexpr int kIters = 5000;
        {
            std::vector<std::jthread> workers;
            for (int t = 0; t < kThreads; ++t) {
                workers.emplace_back([&]() {
                    for (int i = 0; i < kIters; ++i) {
                        agg.record_hit_indexed(0);
                        agg.record_hit_indexed(idx_us);
                        agg.record_hit("JP");
                        agg.record_hit("DE"); // dynamically claimed under concurrency
                    }
                });
            }
        }
        std::vector<std::string> days, regions;
        std::vector<std::int64_t> counts;
        const std::size_t n = agg.drain_pending(days, regions, counts);
        check(n == 4, "SiteTrafficAggregator drained 4 distinct regions");
        std::unordered_map<std::string, std::int64_t> by_reg;
        for (std::size_t i = 0; i < n; ++i) {
            check(days[i].size() == 10 && days[i][4] == '-' && days[i][7] == '-', "UTC ISO date formatted");
            by_reg[regions[i]] += counts[i];
        }
        const std::int64_t expected = static_cast<std::int64_t>(kThreads) * kIters;
        check(by_reg["unknown"] == expected && by_reg["US"] == expected &&
              by_reg["JP"] == expected && by_reg["DE"] == expected,
              "SiteTrafficAggregator zero lost hits under 8-thread concurrency");
        check(agg.drain_pending(days, regions, counts) == 0, "SiteTrafficAggregator empty after drain");
    }

    // 4. Wait-free FilteredListFrameCache concurrent readers + writers
    {
        using Cache = server::FilteredListFrameCache;
        Cache cache;
        std::vector<std::jthread> workers;
        for (int t = 0; t < 8; ++t) {
            workers.emplace_back([&, t]() {
                for (int i = 0; i < 2000; ++i) {
                    const int k = (i + t * 7) & 63;
                    std::string scope = "cat|" + std::to_string(k);
                    Cache::Key key{scope, static_cast<std::size_t>(k * 10), 20, k, std::nullopt};
                    bool admit = false;
                    auto f = cache.lookup(key, admit);
                    if (f) {
                        check(f->size() == 1 && (*f)[0] == static_cast<std::uint8_t>(k), "FilteredListFrameCache exact hit value");
                    } else if (admit) {
                        auto stored = cache.add(key, {static_cast<std::uint8_t>(k)});
                        check(stored && stored->size() == 1 && (*stored)[0] == static_cast<std::uint8_t>(k),
                              "FilteredListFrameCache admitted value matches");
                    }
                }
            });
        }
    }

    // 5. Lock-free GCRA Rate Limiter: strict burst + 429 enforcement & multi-IP isolation via HttpServer pipeline
    {
        http::Router router;
        router.add(http::Method::Get, "/api/v2/gcra-test", [](const http::Request&) {
            return http::Response::text("ok", 200);
        }, {http::RatePolicy::Query, false, false, true});
        http::RequestPipelineConfig cfg;
        cfg.query_rate_per_sec = 10; // burst = 10 tokens (11 allowed immediately: tat starts at now+e, allows up to +10*e)
        http::HttpServer srv(router, cfg);

        int allowed = 0;
        int limited = 0;
        for (int i = 0; i < 30; ++i) {
            http::Request r;
            r.method = http::Method::Get;
            r.path = "/api/v2/gcra-test";
            r.remote_ip = "203.0.113.10";
            auto resp = srv.dispatch_through_pipeline(r);
            if (resp.status == 200) ++allowed;
            else if (resp.status == 429) ++limited;
            else check(false, "unexpected status from GCRA test");
        }
        check(allowed >= 10 && allowed <= 12 && limited >= 18, "Lock-free GCRA enforces strict burst + 429");

        // Distinct IP must remain completely unthrottled (multi-IP isolation under 512 distinct IPs)
        for (int ip = 1; ip <= 512; ++ip) {
            http::Request r;
            r.method = http::Method::Get;
            r.path = "/api/v2/gcra-test";
            r.remote_ip = std::format("198.51.{}.{}", (ip >> 8) & 255, ip & 255);
            auto resp = srv.dispatch_through_pipeline(r);
            check(resp.status == 200, "Lock-free GCRA isolates distinct IPs cleanly");
        }

        // Concurrent multi-thread hammer on the same IP under lock-free GCRA
        std::atomic<int> conc_ok{0};
        std::atomic<int> conc_429{0};
        {
            std::vector<std::jthread> ths;
            for (int t = 0; t < 8; ++t) {
                ths.emplace_back([&]() {
                    for (int i = 0; i < 20; ++i) {
                        http::Request r;
                        r.method = http::Method::Get;
                        r.path = "/api/v2/gcra-test";
                        r.remote_ip = "203.0.113.99";
                        auto resp = srv.dispatch_through_pipeline(r);
                        if (resp.status == 200) conc_ok.fetch_add(1, std::memory_order_relaxed);
                        else if (resp.status == 429) conc_429.fetch_add(1, std::memory_order_relaxed);
                    }
                });
            }
        }
        check(conc_ok.load() + conc_429.load() == 160 && conc_ok.load() <= 14 && conc_429.load() >= 146,
              "Lock-free GCRA preserves tight concurrent burst bound across 8 threads");
    }

    std::cout << "  [PASS] Lock-Free Primitives & Hot Paths (MPSC 400K FIFO, Compact RCU, Striped Traffic, Wait-Free List Cache, Atomic GCRA)\n";
}

} // namespace

int main() {
    std::cout << "Running FsusBlogV3 C++23 Module Self-Test Suite...\n";
    test_aeds_and_wire();
    test_aeds_crc16_fold_boundaries();
    test_fixed_huffman_packing_parity();
    test_low_level_primitives_and_crypto();
    test_quic_tls_crypto_and_udp_primitives();
    test_quic_wire_and_packet_crypto();
    test_quic_tls13_handshake();
    test_quic_connection_and_recovery();
    test_http3_qpack_and_connection();
    test_http3_integrated_pipeline();
    test_p256_rfc6979_vectors();
    test_utf8_ascii_prefix_boundaries();
    test_pg_incremental_message_reader();
    test_pg_wire_sbo_binary_arrays_and_rowview();
    test_wait_free_striped_rcu();
    test_lock_free_primitives_and_hot_paths();
    test_publication_reaper_lifetimes();
    test_public_article_timestamp_rendering();
    test_public_article_shell_splice();
    test_http2_frame_codec();
    test_http2_hpack();
    test_http2_connection_ingress();
    test_http2_request_and_response_fields();
    test_http2_data_windows();
    test_http2_protocol_hardening();
    test_http2_adaptive_transport();
    test_http2_short_write_queue();
    test_http2_inline_control_frames();
    test_http2_output_gather_batch();
    test_http2_interleaved_output_owners();
    test_http1_fragmented_body_pipeline();
    test_http2_late_completion();
    test_http2_integrated_pipeline();
    test_markdown_inline_run_boundaries();
    test_markdown_summary_prefix();
    test_zip_and_image_and_js();
    test_v1_crypto_redis_js_lua();
    test_wand_lsm_fspt_and_disk_spooled_wide_search();
    test_filtered_list_frame_cache();
    test_tiered_caches_and_projections();
    test_http_pipeline_router_gzip_and_live_reactor();
    if (sys::getenv_opt("FSUSBLOG_COLD_FLIGHT_CONTENTION_PROBE") == "1") probe_cold_flight_worker_contention();
    if (sys::getenv_opt("FSUSBLOG_COLD_LANE_PROBE") == "1") probe_distinct_cold_render_isolation();
    test_adversarial_tail_latency_and_reactor_isolation();
    run_microbenchmarks();
    std::cout << "\nALL C++23 MODULE SELF-TESTS PASSED!\n";
    return 0;
}
