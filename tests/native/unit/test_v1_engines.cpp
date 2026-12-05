import std;
import fsus.types;
import fsus.sys;
import fsus.crypto;
import fsus.zip;
import fsus.image;
import fsus.js;
import fsus.lua;
import fsus.v1_crypto;
import fsus.redis;
import fsus.test;
import fsus.test.http;

using namespace fsus;
using fsus::test::check;
using fsus::test::require;

namespace {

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

    check(norm_png.content_hash == crypto::Sha256::hash(norm_png.bytes), "PNG content digest describes normalized bytes");

    auto jpg_bytes = image::encode_jpeg_q90(bmp);
    auto norm_jpg = image::normalize_media_image("photo.jpg", image::MediaFormat::Jpeg, jpg_bytes);
    check(norm_jpg.width == 4 && norm_jpg.height == 4 && image::matches_published_magic(norm_jpg.bytes, image::MediaFormat::Jpeg), "JPEG Q90 normalize");

    // 64x64 smooth gradient + multi-block JPEG Q90 (integer Loeffler-LLM DCT + 9-bit Huff LUT) and PNG roundtrip
    {
        image::RgbaBitmap big_bmp{64, 64, std::vector<std::uint8_t>(64 * 64 * 4, 255)};
        for (int y = 0; y < 64; ++y) {
            for (int x = 0; x < 64; ++x) {
                std::size_t off = (static_cast<std::size_t>(y) * 64 + static_cast<std::size_t>(x)) * 4;
                big_bmp.pixels[off + 0] = static_cast<std::uint8_t>(16 + x * 3);
                big_bmp.pixels[off + 1] = static_cast<std::uint8_t>(220 - y * 3);
                big_bmp.pixels[off + 2] = static_cast<std::uint8_t>(64 + ((x + y) & 127));
                big_bmp.pixels[off + 3] = 255;
            }
        }
        auto big_png = image::encode_png(big_bmp);
        auto dec_png = image::decode_png(big_png);
        check(dec_png.has_value() && dec_png->width == 64 && dec_png->height == 64 && dec_png->pixels == big_bmp.pixels,
              "64x64 PNG lossless roundtrip");
        auto big_jpg = image::encode_jpeg_q90(big_bmp);
        auto dec_jpg = image::decode_jpeg(big_jpg);
        require(dec_jpg.has_value() && dec_jpg->width == 64 && dec_jpg->height == 64, "64x64 JPEG Q90 decode");
        int max_channel_diff = 0;
        for (std::size_t i = 0; i < big_bmp.pixels.size(); ++i) {
            max_channel_diff = std::max(max_channel_diff,
                std::abs(static_cast<int>(big_bmp.pixels[i]) - static_cast<int>(dec_jpg->pixels[i])));
        }
        check(max_channel_diff <= 14, "64x64 JPEG Q90 integer Loeffler-LLM DCT roundtrip accuracy");
    }

    // DEFLATE inflate wide-copy edge cases (dist==1 RLE, dist==2/3 overlap, dist>=len)
    {
        std::vector<std::uint8_t> lz_cases;
        lz_cases.insert(lz_cases.end(), 2048, 0x41u); // dist == 1
        for (int i = 0; i < 600; ++i) { lz_cases.push_back(0x12u); lz_cases.push_back(0x34u); } // dist == 2
        for (int i = 0; i < 500; ++i) { lz_cases.push_back('a'); lz_cases.push_back('b'); lz_cases.push_back('c'); } // dist == 3
        for (int i = 0; i < 400; ++i) {
            const char pat[13] = {'F','s','u','s','B','l','o','g','V','3','L','Z','!'};
            lz_cases.insert(lz_cases.end(), pat, pat + 13);
        }
        auto gz_lz = zip::gzip_compress(lz_cases, 6);
        auto ungz_lz = zip::gzip_decompress(gz_lz);
        check(ungz_lz.has_value() && *ungz_lz == lz_cases, "DEFLATE wide-copy inflate roundtrip (dist 1/2/3/13)");
        auto zl_lz = zip::zlib_compress(lz_cases, 1);
        auto unzl_lz = zip::zlib_decompress(zl_lz);
        check(unzl_lz.has_value() && *unzl_lz == lz_cases, "Zlib wide-copy inflate roundtrip");
    }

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

    // Overlapping small-distance (dist=1..7) LZ77 copy parity across both fast-loop and tight max_output_bytes tail paths.
    for (std::size_t period = 1; period <= 7; ++period) {
        std::string rep;
        rep.reserve(4096);
        for (std::size_t i = 0; i < 4096; ++i) {
            rep.push_back(static_cast<char>('a' + (i % period)));
        }
        for (int lvl : {1, 6}) {
            const auto gz = zip::gzip_compress(as_bytes(rep), lvl);
            const auto dec_full = zip::gzip_decompress(gz);
            const auto dec_exact = zip::gzip_decompress(gz, rep.size());
            check(dec_full && std::ranges::equal(*dec_full, as_bytes(rep)) &&
                  dec_exact && std::ranges::equal(*dec_exact, as_bytes(rep)),
                  "DEFLATE inflate handles overlapping small-distance matches cleanly");
        }
    }

    // Crafted dynamic Huffman stream with <=11-bit length=258 + >9-bit (11-bit) distance code
    // exercising the fast-loop de==0 slow-distance fallback and exact max_output_bytes boundaries around 320B slack.
    {
        std::vector<std::uint8_t> stream;
        std::uint64_t bbuf = 0;
        int bcnt = 0;
        auto put = [&](std::uint32_t bits, int n) {
            bbuf |= (static_cast<std::uint64_t>(bits) << bcnt);
            bcnt += n;
            while (bcnt >= 8) {
                stream.push_back(static_cast<std::uint8_t>(bbuf & 0xFFu));
                bbuf >>= 8;
                bcnt -= 8;
            }
        };
        auto rev = [](std::uint32_t v, int n) {
            std::uint32_t r = 0;
            for (int i = 0; i < n; ++i) r = (r << 1) | ((v >> i) & 1u);
            return r;
        };
        put(1, 1); put(2, 2); // BFINAL=1, BTYPE=2 (dynamic)
        put(29, 5); put(11, 5); put(15, 4); // HLIT=286, HDIST=12, HCLEN=19
        constexpr int Order[19] = {16,17,18,0,8,7,9,6,10,5,11,4,12,3,13,2,14,1,15};
        for (int i = 0; i < 19; ++i) put(Order[i] <= 15 ? 4u : 0u, 3);
        auto emit_cl = [&](int s) { put(rev(static_cast<std::uint32_t>(s), 4), 4); };
        for (int s = 0; s < 286; ++s) emit_cl((s == 0 || s == 1 || s == 256 || s == 285) ? 2 : 0);
        for (int d = 0; d < 12; ++d) emit_cl(d < 10 ? (d + 1) : 11);
        auto emit_lit = [&](int s) {
            int c = (s == 0) ? 0 : (s == 1 ? 1 : (s == 256 ? 2 : 3));
            put(rev(static_cast<std::uint32_t>(c), 2), 2);
        };
        auto emit_dist = [&](int d) {
            if (d < 10) { int l = d + 1; put(rev((1u << l) - 2u, l), l); }
            else if (d == 10) put(rev((1u << 11) - 2u, 11), 11);
            else put(rev((1u << 11) - 1u, 11), 11);
        };
        for (int i = 0; i < 64; ++i) emit_lit(i & 1);
        for (int i = 0; i < 12; ++i) {
            emit_lit(i & 1);
            emit_lit(285); // length 258
            emit_dist(10); // 11-bit distance code (>9-bit LUT)
            put(static_cast<std::uint32_t>(i & 15), 4);
        }
        emit_lit(256);
        if (bcnt > 0) stream.push_back(static_cast<std::uint8_t>(bbuf & 0xFFu));

        const auto full = zip::inflate_raw(stream, 65536);
        require(full.has_value() && full->size() == 64 + 12 * 259,
                "DEFLATE inflate handles >9-bit distance codes inside the unchecked fast loop");
        const auto exact = zip::inflate_raw(stream, full->size());
        const auto under = zip::inflate_raw(stream, full->size() - 1);
        check(exact.has_value() && *exact == *full && !under.has_value(),
              "DEFLATE inflate enforces exact max_output_bytes across 320-byte fast-loop slack");
    }
}

void test_v1_biguint_division() {
    using v1_crypto::BigUint;
    constexpr std::array cases{
        std::array{"0000", "001", "0", "0"},
        std::array{"0001", "0000001", "1", "0"},
        std::array{"0001", "2", "0", "1"},
        std::array{"000000017", "00017", "1", "0"},
        std::array{"000000017", "07", "3", "2"},
        std::array{"10000000000000001", "10000000000000000", "1", "1"},
        std::array{"ffffffffffffffffffffffffffffffffffffffffffffffff", "80000000000000000000000000000001",
                   "1ffffffffffffffff", "7ffffffffffffffe0000000000000000"},
        std::array{"ffffffffffffffffffffffffffffffffffffffffffffffff", "ffffffffffffffff",
                   "100000000000000010000000000000001", "0"},
        std::array{"1000000000000000000000000000000000000000000000000", "100000000000000000000000000000001",
                   "ffffffffffffffff", "ffffffffffffffff0000000000000001"},
        std::array{"100000000000000000000000000000000", "ffffffffffffffffffffffffffffffff", "1", "1"},
        // Knuth Algorithm D adversarial cases: u[j+n] == v[n-1] with rhat >= 2^64, D6 add-back, and 2048/1024-bit
        std::array{"8000000000000000fffffffffffffffeffffffffffffffffffffffffffffffff",
                   "8000000000000000ffffffffffffffff0000000000000001",
                   "ffffffffffffffff",
                   "8000000000000000fffffffffffffffe0000000000000000"},
        std::array{"7fffffffffffffff000000000000000000000000000000000000000000000001",
                   "8000000000000000ffffffffffffffff0000000000000001",
                   "fffffffffffffffc",
                   "4fffffffffffffffb0000000000000005"},
    };
    for (const auto& [dividend, divisor, quotient, remainder] : cases) {
        const auto a = BigUint::from_hex(dividend).value();
        const auto b = BigUint::from_hex(divisor).value();
        const auto [q, r] = BigUint::divmod(a, b);
        check(q.to_hex() == quotient && r.to_hex() == remainder, "V1 BigUint division preserves quotient and remainder");
        check(BigUint::mod(a, b).to_hex() == remainder, "V1 BigUint remainder-only path agrees with division");
    }

    // Chunked base-10 parsing parity (BN254 base field prime p, 77 decimal digits)
    const auto p_dec = BigUint::from_dec("21888242871839275222246405745257275088696311157297823662689037894645226208583").value();
    check(p_dec.to_hex() == "30644e72e131a029b85045b68181585d97816a916871ca8d3c208c16d87cfd47",
          "V1 BigUint::from_dec 19-digit chunking matches exact BN254 prime hex");
    check(!BigUint::from_dec("1234a").has_value() && !BigUint::from_dec("").has_value(),
          "V1 BigUint::from_dec rejects invalid input");

    bool divmod_rejects_zero = false;
    try {
        (void)BigUint::divmod(BigUint(1), {});
    } catch (const std::runtime_error&) {
        divmod_rejects_zero = true;
    }
    check(divmod_rejects_zero, "V1 BigUint division rejects a zero divisor");

    bool mod_rejects_zero = false;
    try {
        (void)BigUint::mod({}, {});
    } catch (const std::runtime_error&) {
        mod_rejects_zero = true;
    }
    check(mod_rejects_zero, "V1 BigUint remainder rejects a zero divisor");
}

// Independently signed and verified with OpenSSL using SHA-256, PSS and
// a 32-byte salt. Only public components and signatures are retained.
struct PublicPssVector { std::size_t bits; std::string_view n; std::string_view signature; };
constexpr std::string_view kPssMessage = "fsusblog v3 public verification regression";
constexpr std::array<PublicPssVector, 2> kPssVectors{{
        { 1024,
            "b8111764f02d4c5866bb43c82b7899d2da607b2a47015ff98e6430fd376c8d56"
            "f926058c71edff561ce9d6d32a11072e809f9c43032f1e17825c8e0ce12836d5"
            "562297f7e58ad09cf881b8324b121a0627e1193788d14b5e673f57f592ed763f"
            "098d45e7bc1883ba62a771ea240bc347b84eea60b365d653a7fc5607f50c2845",
            "b4e169afa760f463a980792f655605bb0502e067654a91946b5a6c08c45bb3f5"
            "0e8acddbae7bc5bf0a46634d0a43e4c89037080d9a147b534aa522ff600c9add"
            "03f19b8867b857b1b3af69c2cc0a82828b5e7a765948920f50675912c88ebb2e"
            "5474064a801718a1f18e795fb6ab237dbdcde2f1c6c2c5c348d5e1a90ce9fc13" },
        { 2048,
            "a68c12d4a2ee00dd4752a05df5d0f1882f7e609469a51277176e8cac7c4a4e92"
            "5b9145c484ce28fb787b14ca75462c29943858f3568985292ba7c95f2f0b544d"
            "6c0744ad56314938360075a5f66addfbfef7698ff91379e5f1d227fe6254b9e5"
            "415416b12e86dbe54a4fa0d745b67c8054cde4b99f1788f91ec2efe8c686c928"
            "766864b5c9fe2186187d067718eb4f2091363fcc57c575af385a8cdb38e1bb44"
            "c2e2d4b7959ae1a65954770af90a18a27755c7bdcffc2cb65d5011d86fc86acc"
            "ab7a33ecd6f9da8e378c083387966ea44a8c1bc118489b4bfbd446ff6b4079b1"
            "636efd10f38b9a7ffc957b3ad1478a24191ee024c3fe1de309d9b2528c78ed3f",
            "8a30870b56056c7c0ab4ae6cd6a61b0c0fe590a9a3157b7175a1d557359addf1"
            "45728b99ab20bc410a2f325009caccdae0b069c0076efa9e50f0b4f625fccd0f"
            "c87b5a9c3642b3a5c492a25a55649c8e63acf0444200f6cb91cca90eb05a314a"
            "4644f01df4d92ee816762c671f35d7e0ea2e66442addb31982db80bfab6a8e53"
            "a471b4c3d3e4058e649b2debd9679e6700791879e22ac69b91ed6ac8e1672e42"
            "16946eda64701f7ff66aa4da97bcf2788dbfea3792103781ccd17ce472e22fda"
            "4f893f704abb45b5b000fc48eebef1902e864d4b79c529ac3805ca89c5b4bd79"
            "8815b0bf16d701efe942aac013feba45fb91a9c34d8cc9f928426e788a82f1a2" },
}};

void test_v1_public_rsa_pss() {
    using namespace v1_crypto;
    for (const auto& fixture : kPssVectors) {
        const BlindRsaPublicKey pub{BigUint::from_hex(fixture.n).value(), BigUint(65537), fixture.bits / 8};
        const auto sig = from_hex(fixture.signature).value();
        check(blind_rsa_verify(pub, as_bytes(kPssMessage), sig), "OpenSSL RSA-PSS signature verifies");
        check(!blind_rsa_verify(pub, as_bytes("different message"), sig), "Modified RSA-PSS message is rejected");
        auto bad = sig;
        bad.front() ^= 0x01;
        check(!blind_rsa_verify(pub, as_bytes(kPssMessage), bad), "Modified RSA-PSS signature is rejected");
        check(!blind_rsa_verify(pub, as_bytes(kPssMessage), std::span(sig).first(sig.size() - 1)),
              "Truncated RSA-PSS signature is rejected");
        check(!blind_rsa_verify(pub, as_bytes(kPssMessage), pub.n.to_be_bytes(pub.mod_bytes)),
              "RSA-PSS signature equal to modulus is rejected");
    }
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
    // Verify CRT signing matches non-CRT private exponentiation byte-for-byte
    v1_crypto::BlindRsaKeyPair rkp_no_crt{rkp.pub, rkp.d, {}, {}, {}, {}, {}};
    auto bsig_no_crt = v1_crypto::blind_rsa_sign(rkp_no_crt, bst->blinded_msg);
    check(bsig_no_crt.has_value() && *bsig == *bsig_no_crt,
          "Blind RSA-PSS CRT sign matches full mod_pow byte-for-byte");
    const std::vector<std::uint8_t> invalid_response(bsig->size(), 0);
    check(!v1_crypto::blind_rsa_finalize(rkp.pub, *bst, invalid_response).has_value(),
          "Blind RSA-PSS does not release an invalid unblinded signature");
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

    // On-curve BN254 twist point NOT in the prime-order G2 subgroup must be rejected by Frobenius check
    auto non_g2_y0 = v1_crypto::BigUint::from_dec(
        "7292567877523311580221095596750716176434782432868683424513645834767876293070").value();
    auto non_g2_y1 = v1_crypto::BigUint::from_dec(
        "19659275751359636165940301690575149581329631496732780143538578556285923319774").value();
    v1_crypto::Bn254G2 non_g2{
        {{2, 0, 0, 0}, {1, 0, 0, 0}},
        {{non_g2_y0.limbs[0], non_g2_y0.limbs[1], non_g2_y0.limbs[2], non_g2_y0.limbs[3]},
         {non_g2_y1.limbs[0], non_g2_y1.limbs[1], non_g2_y1.limbs[2], non_g2_y1.limbs[3]}},
        false,
    };
    check(non_g2.is_on_curve(), "Adversarial non-G2 point lies on E'(Fp2)");
    v1_crypto::Groth16Proof non_g2_proof = proof;
    non_g2_proof.b = non_g2;
    check(!v1_crypto::groth16_verify(vk, non_g2_proof, pub_in),
          "BN254 Groth16 rejects on-curve non-G2 cofactor point");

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

    // 7. Phase 5 Zero-Exception JS/Lua Control Flow, Hybrid LuaTable, Direct Methods, Precompiled RegExp & Non-Throwing DirFd
    {
        js::JsHookRequest js_cf{
            .plugin_id = "phase5-js",
            .source = R"(export default {
                id: "phase5-js",
                hooks: {
                    "comment.submit.before": (ctx) => {
                        let finCount = 0;
                        const helper = (limit) => {
                            let acc = 0;
                            for (let i = 1; i <= limit; i++) {
                                try {
                                    if (i === 2) continue;
                                    if (i === 5) return acc;
                                    acc += i;
                                } finally {
                                    finCount++;
                                }
                            }
                            return acc;
                        };
                        const r1 = helper(10); // i=1 (+1), i=2 (cont), i=3 (+3), i=4 (+4), i=5 (return 8); finCount=5
                        const uType = typeof neverDeclaredIdent;
                        const s = "  Hello, V3!  ";
                        const detachedTrim = s.trim;
                        const cleaned = detachedTrim().replaceAll("l", "L");
                        const arr = [1, 2, 3, 4];
                        arr.push(5);
                        const evens = arr.filter((x) => x % 2 === 0).map((x) => x * 10);
                        const rx = new RegExp("v3", "i");
                        let hits = 0;
                        for (let k = 0; k < 20; k++) {
                            if (rx.test(cleaned)) hits++;
                        }
                        return { r1, finCount, uType, cleaned, evens, hits };
                    }
                }
            };)",
            .hook_name = "comment.submit.before",
            .payload_json = "{}",
            .config_json = "{}",
            .capabilities = {},
            .timeout_ms = 100,
        };
        auto jcf_res = js::run_v1_plugin_hook(js_cf);
        check(jcf_res.ok &&
              jcf_res.result_json.find("\"r1\":8") != std::string::npos &&
              jcf_res.result_json.find("\"finCount\":5") != std::string::npos &&
              jcf_res.result_json.find("\"uType\":\"undefined\"") != std::string::npos &&
              jcf_res.result_json.find("\"cleaned\":\"HeLLo, V3!\"") != std::string::npos &&
              jcf_res.result_json.find("[20,40]") != std::string::npos &&
              jcf_res.result_json.find("\"hits\":20") != std::string::npos,
              "JS zero-exception ExecFlow (return/continue/finally), typeof, direct+detached methods & precompiled RegExp");

        auto lcf = lua::eval_sandboxed_lua(R"(
            local function scan(n)
                local sum = 0
                for i = 1, n do
                    if i == 6 then break end
                    sum = sum + i
                end
                return sum
            end
            local t = {}
            t[1] = 10
            t[2] = 20
            t[4] = 40
            local len_before = #t
            t[3] = 30
            local len_promoted = #t
            table.insert(t, 50)
            local len_after_insert = #t
            t[3] = nil
            local len_with_hole = #t
            t.extra = "ok"
            local pcount = 0
            for k, v in pairs(t) do pcount = pcount + 1 end
            local good_num = tonumber("123.5")
            local bad_num = tonumber("not_a_number")
            local ok_pcall, err_pcall = pcall(function() error("boom") end)
            return {
                s = scan(20),
                lb = len_before,
                lp = len_promoted,
                li = len_after_insert,
                lh = len_with_hole,
                pc = pcount,
                gn = good_num,
                bn = bad_num == nil,
                pok = ok_pcall,
                perr = err_pcall
            }
        )");
        check(lcf.ok &&
              lcf.result_json.find("\"s\":15") != std::string::npos &&
              lcf.result_json.find("\"lb\":2") != std::string::npos &&
              lcf.result_json.find("\"lp\":4") != std::string::npos &&
              lcf.result_json.find("\"li\":5") != std::string::npos &&
              lcf.result_json.find("\"lh\":2") != std::string::npos &&
              lcf.result_json.find("\"pc\":5") != std::string::npos &&
              lcf.result_json.find("\"gn\":123.5") != std::string::npos &&
              lcf.result_json.find("\"bn\":true") != std::string::npos &&
              lcf.result_json.find("\"pok\":false") != std::string::npos,
              "Lua zero-exception ExecFlow, hybrid array/hash LuaTable promotion/holes, pairs, tonumber & pcall");

        // Non-throwing DirFd::try_open_dir & try_open_readonly_no_follow
        const auto tmp = std::filesystem::temp_directory_path() /
            std::format("fsus_p5_dirfd_{}", monotonic_ns());
        std::filesystem::create_directories(tmp);
        {
            auto d = sys::DirFd::try_open_dir(tmp.string(), false);
            require(d.has_value(), "DirFd::try_open_dir opens valid directory");
            const std::string payload = "hello-phase5";
            d->atomic_write_file("sample.txt", as_bytes(payload));
            std::size_t sz = 0;
            auto f_ok = d->try_open_readonly_no_follow("sample.txt", &sz);
            check(f_ok.has_value() && sz == payload.size(), "try_open_readonly_no_follow opens regular file and returns exact size");
            check(!d->try_open_readonly_no_follow("does_not_exist.txt", &sz).has_value(),
                  "try_open_readonly_no_follow returns nullopt on ENOENT without throwing");
            check(!d->try_open_readonly_no_follow("../escape", &sz).has_value(),
                  "try_open_readonly_no_follow rejects path traversal without throwing");
            std::filesystem::create_symlink(tmp / "sample.txt", tmp / "link.txt");
            check(!d->try_open_readonly_no_follow("link.txt", &sz).has_value(),
                  "try_open_readonly_no_follow rejects symlink via O_NOFOLLOW");
        }
        check(!sys::DirFd::try_open_dir((tmp / "no_such_dir").string(), false).has_value(),
              "DirFd::try_open_dir returns nullopt on missing directory");
        std::error_code ec;
        std::filesystem::remove_all(tmp, ec);
    }

    // 8. Phase 11 Bytecode VM edge cases: closures/upvalues, recursion, multi-return, varargs,
    //    nested try/catch/finally unwinding, fast & fallback RegExp, and const enforcement
    {
        auto lua_edge = lua::eval_sandboxed_lua(R"(
            local function fact(n)
                if n <= 1 then return 1 end
                return n * fact(n - 1)
            end
            local count = 0
            local function inc(delta)
                count = count + delta
                return count
            end
            local fns = {}
            for i = 1, 3 do
                fns[i] = function() return i * 10 end
            end
            local function multi(a, ...)
                local b, c = ...
                return a, (b or 0) + (c or 0)
            end
            local x, y = multi(7, 10, 20)
            x, y = y, x
            local rsum = 0
            local k = 1
            repeat
                rsum = rsum + k
                k = k + 1
            until k > 4
            local isum = 0
            for idx, v in ipairs({3, 6, 9}) do isum = isum + idx * v end
            return {
                f5 = fact(5),
                c1 = inc(2),
                c2 = inc(5),
                cap = fns[1]() + fns[2]() + fns[3](),
                swapped = x * 100 + y,
                rsum = rsum,
                isum = isum,
            }
        )");
        check(lua_edge.ok &&
              lua_edge.result_json.find("\"f5\":120") != std::string::npos &&
              lua_edge.result_json.find("\"c1\":2") != std::string::npos &&
              lua_edge.result_json.find("\"c2\":7") != std::string::npos &&
              lua_edge.result_json.find("\"cap\":60") != std::string::npos &&
              lua_edge.result_json.find("\"swapped\":3007") != std::string::npos &&
              lua_edge.result_json.find("\"rsum\":10") != std::string::npos &&
              lua_edge.result_json.find("\"isum\":42") != std::string::npos,
              "Lua bytecode VM recursion, mutable/loop upvalues, varargs, multi-return swap, repeat-until & ipairs");

        js::JsHookRequest js_edge{
            .plugin_id = "phase11-js-edge",
            .source = R"(export default {
                id: "phase11-js-edge",
                hooks: {
                    "comment.submit.before": (ctx) => {
                        function fact(n) { return n <= 1 ? 1 : n * fact(n - 1); }
                        const addDef = (a, b = a + 10) => a + b;
                        let shared = 0;
                        const bump = (d) => { shared += d; return shared; };
                        let outerFin = 0;
                        let innerFin = 0;
                        try {
                            for (const n of [1, 2, 3, 4]) {
                                try {
                                    if (n === 3) break;
                                    bump(n);
                                } finally {
                                    innerFin++;
                                }
                            }
                        } finally {
                            outerFin++;
                        }
                        let constErr = "";
                        try { const k = 1; k = 2; } catch (e) { constErr = e.message; }
                        const anchorRx = new RegExp("^hello$", "i");
                        const complexRx = new RegExp("[0-9]+-[a-z]+", "i");
                        const detachedTest = anchorRx.test;
                        let keyCount = 0;
                        for (const key in { a: 1, b: 2, c: 3 }) { keyCount++; }
                        return {
                            f5: fact(5),
                            def: addDef(5),
                            shared,
                            innerFin,
                            outerFin,
                            hasConstErr: constErr.includes("constant"),
                            rxAnchorHit: detachedTest("HELLO"),
                            rxAnchorMiss: anchorRx.test("hello!"),
                            rxComplex: complexRx.test("id-42-abc"),
                            keyCount,
                        };
                    }
                }
            };)",
            .hook_name = "comment.submit.before",
            .payload_json = "{}",
            .config_json = "{}",
            .capabilities = {},
            .timeout_ms = 100,
        };
        auto je = js::run_v1_plugin_hook(js_edge);
        check(je.ok &&
              je.result_json.find("\"f5\":120") != std::string::npos &&
              je.result_json.find("\"def\":20") != std::string::npos &&
              je.result_json.find("\"shared\":3") != std::string::npos &&
              je.result_json.find("\"innerFin\":3") != std::string::npos &&
              je.result_json.find("\"outerFin\":1") != std::string::npos &&
              je.result_json.find("\"hasConstErr\":true") != std::string::npos &&
              je.result_json.find("\"rxAnchorHit\":true") != std::string::npos &&
              je.result_json.find("\"rxAnchorMiss\":false") != std::string::npos &&
              je.result_json.find("\"rxComplex\":true") != std::string::npos &&
              je.result_json.find("\"keyCount\":3") != std::string::npos,
              "JS bytecode VM recursion, default params, closures, nested try/finally break, const error, for-of/in & fast+fallback RegExp");
    }

    std::cout << "  [PASS] RFC 9106 Argon2id, RFC 9474 Blind RSA-PSS, BN254 Pairing + Groth16, RESP3/L2, Upgraded JS & Sandboxed Lua 5.4\n";
}

void test_redis_lockfree_pool_and_pipeline() {
    // Mini loopback mock-RESP server exercising RedisClient's lock-free dual-bitmask pool,
    // speculative recv_nonblocking, reusable tx_buf, single-checkout incr_ex & 1-RTT pipeline_two!
    const int listen_fd = sys::create_nonblocking_listener("127.0.0.1", 0, 64);
    require(listen_fd >= 0, "Mock Redis listener created");
    const std::uint16_t port = sys::socket_local_port(listen_fd);

    std::atomic<bool> stop{false};
    std::atomic<std::int64_t> incr_counter{0};
    std::atomic<std::int64_t> expire_calls{0};
    std::atomic<std::int64_t> del_calls{0};
    std::atomic<std::int64_t> pub_calls{0};
    std::mutex kv_mu;
    std::unordered_map<std::string, std::string> kv;

    std::jthread server([&]() {
        struct Peer {
            int fd = -1;
            std::string rx;
        };
        std::vector<Peer> peers;
        while (!stop.load(std::memory_order_acquire)) {
            while (auto acc = sys::accept_nonblocking(listen_fd)) {
                peers.push_back(Peer{acc->fd, {}});
            }
            bool did_work = false;
            std::array<std::uint8_t, 4096> buf{};
            for (std::size_t i = 0; i < peers.size(); ) {
                bool wb = false;
                auto n = sys::recv_nonblocking(peers[i].fd, buf, wb);
                if (n > 0) {
                    did_work = true;
                    peers[i].rx.append(reinterpret_cast<const char*>(buf.data()), static_cast<std::size_t>(n));
                    std::string out;
                    while (!peers[i].rx.empty()) {
                        auto parsed = redis::RedisClient::parse_resp_frame(peers[i].rx);
                        if (!parsed) break;
                        peers[i].rx.erase(0, parsed->second);
                        const auto& arr = parsed->first.arr_val;
                        if (arr.empty()) continue;
                        const std::string& cmd = arr[0].str_val;
                        if (cmd == "HELLO" || cmd == "PING") {
                            out += "+PONG\r\n";
                        } else if (cmd == "SET" && arr.size() >= 3) {
                            std::lock_guard lk(kv_mu);
                            kv[arr[1].str_val] = arr[2].str_val;
                            out += "+OK\r\n";
                        } else if (cmd == "GET" && arr.size() >= 2) {
                            std::lock_guard lk(kv_mu);
                            auto it = kv.find(arr[1].str_val);
                            if (it == kv.end()) {
                                out += "_\r\n";
                            } else {
                                out += std::format("${}\r\n{}\r\n", it->second.size(), it->second);
                            }
                        } else if (cmd == "INCR") {
                            const auto v = incr_counter.fetch_add(1, std::memory_order_relaxed) + 1;
                            out += std::format(":{}\r\n", v);
                        } else if (cmd == "EXPIRE") {
                            expire_calls.fetch_add(1, std::memory_order_relaxed);
                            out += ":1\r\n";
                        } else if (cmd == "DEL" && arr.size() >= 2) {
                            del_calls.fetch_add(1, std::memory_order_relaxed);
                            std::lock_guard lk(kv_mu);
                            const auto erased = kv.erase(arr[1].str_val);
                            out += std::format(":{}\r\n", erased);
                        } else if (cmd == "PUBLISH") {
                            pub_calls.fetch_add(1, std::memory_order_relaxed);
                            out += ":1\r\n";
                        } else {
                            out += "+OK\r\n";
                        }
                    }
                    if (!out.empty()) {
                        std::size_t off = 0;
                        while (off < out.size()) {
                            bool wwb = false;
                            sys::IoSpan sp{reinterpret_cast<const std::uint8_t*>(out.data() + off), out.size() - off};
                            auto sent = sys::writev_nonblocking(peers[i].fd, std::span<const sys::IoSpan>(&sp, 1), wwb);
                            if (sent > 0) off += static_cast<std::size_t>(sent);
                            else if (wwb) std::this_thread::yield();
                            else break;
                        }
                    }
                    ++i;
                } else if (wb) {
                    ++i;
                } else {
                    sys::close_fd(peers[i].fd);
                    peers.erase(peers.begin() + static_cast<std::ptrdiff_t>(i));
                }
            }
            if (!did_work) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        for (auto& p : peers) sys::close_fd(p.fd);
    });

    redis::RedisConfig rcfg{};
    rcfg.enabled = true;
    rcfg.host = "127.0.0.1";
    rcfg.port = port;
    rcfg.pool_size = 8;
    auto client = std::make_shared<redis::RedisClient>(rcfg);

    check(client->ping(), "RedisClient loopback PING");
    check(client->set_ex("k:alpha", "v1", 60), "RedisClient SET EX");
    check(client->get("k:alpha") == "v1", "RedisClient GET hit");
    check(client->incr_ex("rl:ip", 30) == 1 && expire_calls.load() == 1, "RedisClient incr_ex sets EXPIRE on first increment");
    check(client->incr_ex("rl:ip", 30) == 2 && expire_calls.load() == 1, "RedisClient incr_ex skips EXPIRE on subsequent increment");

    // 1-RTT pipeline_two via TieredL2Cache::invalidate(key, true)
    redis::TieredL2Cache l2(64, client, "t13:");
    l2.put("art:7", "payload-7", 60);
    l2.clear_local();
    check(l2.get("art:7") == "payload-7", "TieredL2Cache L2 backfill via stack-buffered key");
    l2.invalidate("art:7", true);
    check(del_calls.load() == 1 && pub_calls.load() == 1, "TieredL2Cache invalidate pipelines DEL + PUBLISH in 1 RTT");
    check(!l2.get("art:7").has_value(), "TieredL2Cache invalidated in both L1 and L2");

    // 4-thread concurrent stress over lock-free dual-bitmask RedisClient pool
    std::atomic<int> failures{0};
    {
        std::vector<std::jthread> workers;
        for (int t = 0; t < 4; ++t) {
            workers.emplace_back([&, t]() {
                for (int i = 0; i < 40; ++i) {
                    const std::string key = std::format("t{}:{}", t, i);
                    const std::string val = std::format("v{}:{}", t, i);
                    if (!client->set_ex(key, val, 30) || client->get(key) != val) {
                        failures.fetch_add(1, std::memory_order_relaxed);
                    }
                }
            });
        }
    }
    check(failures.load() == 0, "4-thread concurrent lock-free RedisClient pool 160 SET/GET pairs");

    client.reset();
    stop.store(true, std::memory_order_release);
    server.join();
    sys::close_fd(listen_fd);
    std::cout << "  [PASS] Phase 13 Lock-Free RedisClient Pool, Speculative Recv & 1-RTT Pipeline\n";
}

void test_wave3_vm_safety_and_quota_regressions() {
    // 1. Lua VM __index stack-growth UAF regression across Op::GetField, Op::GetTable, and Op::MethodPrep
    {
        const char* lua_src = R"(
            local function grow(n)
                local a, b, c, d, e, f, g, h, i, j, k, l, m, o, p, q, r, s, t, u, v, w, x, y, z =
                    1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25
                if n <= 0 then return a + z end
                return grow(n - 1)
            end
            local obj = {}
            setmetatable(obj, {
                __index = function(self, key)
                    grow(45)
                    if key == "fn" then
                        return function(recv, v) return v + 100 end
                    end
                    return 42
                end
            })
            local k = "dyn"
            local r1 = obj.foo
            local r2 = obj[k]
            local r3 = obj:fn(7)
            return { r1 = r1, r2 = r2, r3 = r3 }
        )";
        auto res = lua::eval_sandboxed_lua(lua_src, 500);
        check(res.ok && res.result_json.find("\"r1\":42") != std::string::npos &&
              res.result_json.find("\"r2\":42") != std::string::npos &&
              res.result_json.find("\"r3\":107") != std::string::npos,
              "Lua __index metamethod stack reallocation preserves GetField/GetTable/MethodPrep results");
    }

    // 2. Lua VM pcall + VM-internal error cannot bypass MaxLuaInstructions
    {
        const char* lua_src = R"(
            local total = 0
            local function burn()
                for i = 1, 800 do
                    total = total + 1
                end
                local bad = nil + 1
            end
            for k = 1, 400 do
                pcall(burn)
            end
            return total
        )";
        auto res = lua::eval_sandboxed_lua(lua_src, 1000);
        check(!res.ok && res.error.find("quota") != std::string::npos &&
              res.instructions_used > lua::MaxLuaInstructions,
              "Lua pcall + VM-internal error enforces MaxLuaInstructions deterministically");
    }

    // 3. Lua VM concurrent multithreaded ipairs + pairs (no stdlib_lua_arena data race)
    {
        std::atomic<int> failures{0};
        {
            std::vector<std::jthread> workers;
            for (int t = 0; t < 8; ++t) {
                workers.emplace_back([&, t]() {
                    const char* script = (t & 1)
                        ? "local s = 0; for i, v in ipairs({10, 20, 30}) do s = s + i * v end; return s"
                        : "local s = 0; for k, v in pairs({a = 3, b = 4, c = 5}) do s = s + v end; return s";
                    const std::string_view expected = (t & 1) ? "140" : "12";
                    for (int iter = 0; iter < 25; ++iter) {
                        auto r = lua::eval_sandboxed_lua(script, 250);
                        if (!r.ok || r.result_json != expected) {
                            failures.fetch_add(1, std::memory_order_relaxed);
                        }
                    }
                });
            }
        }
        check(failures.load() == 0, "Lua concurrent 8-thread ipairs/pairs execution is race-free");
    }

    // 4. JS VM for..in UAF regression when mutating object properties inside loop
    {
        std::string js_src = R"(
            export default {
                id: "forin-uaf",
                hooks: {
                    "markdown.render.before": (ctx) => {
                        const o = { first_key_0123456789_abcdef: 1 };
                        let out = "";
                        for (const k in o) {
                            if (out === "") {
        )";
        for (int i = 0; i < 64; ++i) {
            js_src += "o.extra_prop_" + std::to_string(i) + " = " + std::to_string(i) + ";\n";
        }
        js_src += R"(
                                const arr = [];
                                for (let j = 0; j < 200; j = j + 1) {
                                    arr.push("POISON_POISON_POISON_POISON_" + String(j));
                                }
                                out = k.slice(0);
                            }
                        }
                        return out;
                    }
                }
            };
        )";
        auto res = js::run_pure_plugin({"forin-uaf", js_src, "hello", 250});
        check(res.has_value() && *res == "first_key_0123456789_abcdef",
              "JS for..in loop key remains valid across obj->props reallocation");
    }

    // 5. JS VM try { arr.map(throw) } catch cannot roll back MaxStatements budget
    {
        const char* js_src = R"(
            export default {
                id: "budget-rollback",
                hooks: {
                    "markdown.render.before": (ctx) => {
                        let total = 0;
                        const a = [1, 2];
                        for (let round = 0; round < 30; round = round + 1) {
                            try {
                                a.map((x) => {
                                    for (let i = 0; i < 2000; i = i + 1) {
                                        total = total + 1;
                                    }
                                    throw "rollback";
                                });
                            } catch (e) {
                            }
                        }
                        return String(total);
                    }
                }
            };
        )";
        auto res = js::run_v1_plugin_hook({"budget-rollback", js_src, "markdown.render.before", "{}", "{}", {}, 250});
        check(!res.ok && res.error.find("Statement budget") != std::string::npos,
              "JS try/catch around throwing array callback cannot roll back MaxStatements");
    }

    // 6. JS VM detached bound array method survives nested pool.stack growth
    {
        std::string js_src = R"(
            export default {
                id: "bound-map-stack",
                hooks: {
                    "markdown.render.before": (ctx) => {
                        const grow = (n) => {
        )";
        for (int i = 0; i < 45; ++i) {
            js_src += "const v" + std::to_string(i) + " = " + std::to_string(i) + ";\n";
        }
        js_src += R"(
                            if (n <= 0) return v0 + v44;
                            return grow(n - 1);
                        };
                        const arr = [1, 2, 3, 4];
                        const detached = arr.map;
                        const holder = { run: arr.map };
                        const cb = (x) => { grow(24); return x * 10; };
                        const r1 = detached(cb);
                        const r2 = holder.run(cb);
                        return r1.join(",") + "|" + r2.join(",");
                    }
                }
            };
        )";
        auto res = js::run_pure_plugin({"bound-map-stack", js_src, "hello", 250});
        check(res.has_value() && *res == "10,20,30,40|10,20,30,40",
              "JS detached & object-hosted native_closure calls survive nested stack growth");
    }

    // 7. Lua VM UBSan/OOB/DoS hardening: bitwise non-integers, shifts, string bounds, table.insert bounds, 0-arg math.*
    {
        for (const char* bad_bit : {
                 "return (1e300) & 1",
                 "return (0/0) | 1",
                 "return (1e300) ~ 1",
                 "return ~(1e300)",
                 "return (1e300) << 1",
                 "return (1e300) >> 1",
                 "return math.floor()",
                 "return math.ceil()",
                 "return math.abs()",
                 "return math.sqrt()",
                 "return math.min()",
                 "return math.max()",
                 "local t = {1, 2}; table.insert(t, 1e300, 9); return #t",
                 "local t = {1, 2}; table.insert(t, -1000000000, 9); return #t",
             }) {
            auto r = lua::eval_sandboxed_lua(bad_bit, 100);
            check(!r.ok, "Lua VM rejects non-integer bitwise, 0-arg math.*, and out-of-bounds table.insert cleanly");
        }
        auto sh = lua::eval_sandboxed_lua(
            "local m = -9223372036854775807 - 1; return (1 << 64) + (1 >> 64) + (1 << m) + (1 >> m) + (8 << -2) + (2 >> -2)", 100);
        check(sh.ok && sh.result_json == "10", "Lua bitwise shifts handle >=64, negative, and INT64_MIN cleanly");
        auto ssub = lua::eval_sandboxed_lua(
            "return string.sub('abc', -1e300, 1e300) .. '|' .. string.sub('abc', 1e300) .. '|' .. tostring(string.find('abc', 'a', 1e300))", 100);
        check(ssub.ok && ssub.result_json == "\"abc||nil\"", "Lua string.sub/find clamp extreme float indices cleanly");
    }

    // 8. JS VM UBSan hardening: NaN/Inf/fractional array indexing and String.slice/substring bounds
    {
        const char* js_ub = R"(
            export default {
                id: "js-ub-hardening",
                hooks: {
                    "markdown.render.before": (ctx) => {
                        const a = [10, 20, 30];
                        return String(a[0/0]) + "|" + String(a[1/0]) + "|" + String(a[1.5]) + "|" +
                               "abc".slice(0/0, 1/0) + "|" + "abc".substring(-2147483648, 2);
                    }
                }
            };
        )";
        auto r = js::run_pure_plugin({"js-ub-hardening", js_ub, "hello", 100});
        check(r.has_value() && *r == "undefined|undefined|undefined|abc|ab",
              "JS VM handles NaN/Inf/fractional indexing and extreme slice/substring bounds without UB");
    }
    std::cout << "  [PASS] Wave-3 Lua/JS VM Memory-Safety & Deterministic Quota Hardening\n";
}

// Fast buffered HTTP/1.1 Keep-Alive client for real tail-latency measurements (zero 1-byte read overhead)

const fsus::test::Registrar reg_zip_img_js{"engines", "zip_image_js", fsus::test::Tier::Fast, test_zip_and_image_and_js};
const fsus::test::Registrar reg_huffman{"engines", "fixed_huffman_parity", fsus::test::Tier::Fast, test_fixed_huffman_packing_parity};
const fsus::test::Registrar reg_v1_biguint{"engines", "v1_biguint_division", fsus::test::Tier::Fast, test_v1_biguint_division};
const fsus::test::Registrar reg_v1_public_pss{"engines", "v1_public_rsa_pss", fsus::test::Tier::Fast, test_v1_public_rsa_pss};
const fsus::test::Registrar reg_v1_stack{"engines", "v1_crypto_redis_js_lua", fsus::test::Tier::Fast, test_v1_crypto_redis_js_lua};
const fsus::test::Registrar reg_redis_pool{"engines", "redis_lockfree_pool_and_pipeline", fsus::test::Tier::Fast, test_redis_lockfree_pool_and_pipeline};
const fsus::test::Registrar reg_vm_safety{"engines", "wave3_vm_safety_and_quota", fsus::test::Tier::Fast, test_wave3_vm_safety_and_quota_regressions};

} // namespace
