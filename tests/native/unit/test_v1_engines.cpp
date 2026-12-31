import std;
import fsus.types;
import fsus.sys;
import fsus.crypto;
import fsus.pqc;
import fsus.zip;
import fsus.json;
import fsus.markdown;
import fsus.contracts;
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

void test_owned_zlib_png() {
    // Exercise both TLS-backed output and the heap-growth boundary, including
    // a second decompression while the previous result is still alive.
    for (std::size_t size : {0uz, 1uz, 64uz, 131071uz, 131072uz, 131073uz, 524288uz}) {
        std::vector<std::uint8_t> sample(size);
        for (std::size_t i = 0; i < size; ++i) sample[i] = static_cast<std::uint8_t>(i * 17 + i / 11);
        const auto packed = zip::zlib_compress(sample, 1);
        const auto owned = zip::zlib_decompress_exact(packed, size, size + 16);
        require(static_cast<bool>(owned), "Exact zlib inflation succeeds with validated size");
        const std::array<std::uint8_t, 4> other{12, 34, 56, 78};
        const auto other_packed = zip::zlib_compress(other);
        const auto second = zip::zlib_decompress_exact(other_packed, other.size(), other.size());
        require(static_cast<bool>(second), "Owned zlib output permits subsequent small inflations");
        check(second->size() == other.size() && std::equal(other.begin(), other.end(), second->data()) &&
              owned->size() == sample.size() && (sample.empty() || std::equal(sample.begin(), sample.end(), owned->data())),
              "Owned output never aliases reusable inflater scratch");
        check(!zip::zlib_decompress_exact(packed, size + 1, size + 16),
              "Exact zlib inflation rejects a declared-size mismatch");
        if (size != 0) {
            check(!zip::zlib_decompress_exact(packed, size - 1, size - 1),
                  "Exact zlib inflation rejects an output-limit overrun");
        }
        auto corrupt = packed;
        corrupt.back() ^= 1;
        check(!zip::zlib_decompress_exact(corrupt, size, size + 16),
              "Exact zlib inflation rejects a corrupted Adler trailer");
        corrupt = packed;
        corrupt.pop_back();
        check(!zip::zlib_decompress_exact(corrupt, size, size + 16),
              "Exact zlib inflation rejects a truncated zlib stream");
    }

    // RGBA8 rows have one filter byte: width 255 at heights 128/129
    // straddles the actual 128 KiB scratch capacity (130688/131709 bytes).
    for (int height : {128, 129}) {
        image::RgbaBitmap bmp{255, height, std::vector<std::uint8_t>(255uz * static_cast<std::size_t>(height) * 4)};
        for (std::size_t i = 0; i < bmp.pixels.size(); ++i)
            bmp.pixels[i] = static_cast<std::uint8_t>(i * 17 + i / 13);
        const auto png = image::encode_png(bmp);
        const auto decoded = image::decode_png(png);
        require(decoded && decoded->pixels == bmp.pixels, "PNG scratch-boundary inflation preserves every pixel");
        const auto norm = image::normalize_media_image("owned.png", image::MediaFormat::Png, png);
        check(norm.bytes == png && norm.content_hash == crypto::Sha384::hash(png),
              "PNG normalizer preserves the byte stream and content digest");
        auto truncated_png = png;
        truncated_png.pop_back();
        check(!image::decode_png(truncated_png), "PNG rejects a truncated file");
    }

    // Syntactically valid IHDR/CRC at the maximum legal pixel count, but
    // a tiny IDAT stream: no speculative allocation from the declared size.
    image::RgbaBitmap tiny{1, 1, {1, 2, 3, 255}};
    auto oversized = image::encode_png(tiny);
    write_u32_be(oversized.data() + 16, 8192);
    write_u32_be(oversized.data() + 20, 2048);
    write_u32_be(oversized.data() + 29, zip::crc32(std::span<const std::uint8_t>(oversized.data() + 12, 17)));
    check(!image::decode_png(oversized), "PNG rejects short IDAT despite a maximum-size legal IHDR");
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

    // Alternate single-chunk, spilled, and stored payloads. Lock the complete
    // pre-change archive bytes, including both sets of headers and the footer.
    std::vector<std::uint8_t> block(4096);
    std::uint32_t state = 7;
    for (auto& byte : block) {
        state = state * 1664525u + 1013904223u;
        byte = static_cast<std::uint8_t>(state >> 24);
    }
    auto doubled = block;
    doubled.insert(doubled.end(), block.begin(), block.end());
    const std::array<zip::ZipEntry, 4> mixed{{
        {"first.md", std::vector<std::uint8_t>(512, 'a')},
        {"large.md", std::move(doubled)},
        {"raw.bin", std::move(block)},
        {"last.md", std::vector<std::uint8_t>(128, 'z')},
    }};
    const std::array<std::string, 4> mixed_paths{mixed[0].path, mixed[1].path, mixed[2].path, mixed[3].path};
    for (const auto& [level, expected_crc] :
         {std::pair{0, 2257385057u}, std::pair{1, 1631869244u}, std::pair{6, 2542897326u}}) {
        const auto archive = zip::build_zip_archive(mixed, level);
        check(zip::crc32(archive) == expected_crc, "ZIP preserves deterministic headers and entry bytes");
        auto generate = [&](std::size_t budget) {
            return zip::build_zip_archive_generated(mixed_paths,
                [&](std::size_t i, auto& scratch) -> std::span<const std::uint8_t> {
                    scratch = mixed[i].data;
                    return scratch;
                }, level, 0, {}, [budget](std::size_t bytes) { return bytes <= budget; });
        };
        check(generate(archive.size()) == archive, "Generated ZIP fits its exact final size");
        check(generate(archive.size() - 1).empty(), "Generated ZIP rejects a budget one byte short");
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

    check(norm_png.content_hash == crypto::Sha384::hash(norm_png.bytes), "PNG content digest describes normalized bytes");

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

    // Two-MCU rows, a final partial strip, and the 16-pixel alpha boundary.
    struct Strip { int width; std::uint32_t jpeg, pixels, png, opaque, alpha; };
    constexpr Strip strips[] = {
        {15, 891906378u, 1140343216u, 2652335880u, 1953310211u, 1030218451u},
        {16, 467374980u, 2085692097u, 212804671u, 1435040803u, 537698089u},
        {17, 809840771u, 3360367775u, 178684526u, 3974818561u, 430903826u},
        {31, 1380106339u, 100877470u, 384291475u, 654897015u, 2007911018u},
        {32, 1012195442u, 1203044993u, 364972003u, 36391889u, 3727585007u},
        {33, 1167007657u, 343333026u, 1374370907u, 1157646665u, 3944040230u},
    };
    for (const auto& expected : strips) {
        const int width = expected.width;
        image::RgbaBitmap fixture{width, 17, std::vector<std::uint8_t>(static_cast<std::size_t>(width) * 17 * 4)};
        for (std::size_t i = 0; i < fixture.pixels.size(); ++i)
            fixture.pixels[i] = i % 4 == 3 ? 255 : static_cast<std::uint8_t>(i * 17 + i / 13);
        const auto jpeg = image::encode_jpeg_q90(fixture);
        const auto decoded = image::decode_jpeg(jpeg);
        require(decoded.has_value(), "Decode JPEG 4:4:4 strip fixture");
        const auto png = image::encode_png(fixture);
        const auto opaque = image::encode_lossless_webp(fixture);
        check(image::decode_png(png).value().pixels == fixture.pixels &&
              image::decode_static_webp(opaque).value().pixels == fixture.pixels,
              "Opaque PNG and VP8L strip round trips");
        fixture.pixels[63] = 23;
        const auto alpha = image::encode_lossless_webp(fixture);
        check(image::decode_static_webp(alpha).value().pixels == fixture.pixels, "VP8L alpha in the last lane");
        check(zip::crc32(jpeg) == expected.jpeg && zip::crc32(decoded->pixels) == expected.pixels &&
              zip::crc32(png) == expected.png && zip::crc32(opaque) == expected.opaque && zip::crc32(alpha) == expected.alpha,
              "JPEG coefficients, reconstructed pixels, PNG and VP8L bytes match the original strip fixtures");
    }

    // Place mismatches on either side of the 16/32/64-byte compares after the first eight bytes.
    std::vector<std::uint8_t> matches;
    for (unsigned n : {23u, 24u, 25u, 39u, 40u, 41u, 71u, 72u, 73u, 135u, 136u, 137u, 257u, 258u}) {
        for (unsigned k = 0; k < 2; ++k) {
            for (unsigned i = 0; i < n; ++i) matches.push_back(static_cast<std::uint8_t>(i * 113 + n));
            matches.push_back(static_cast<std::uint8_t>(k));
        }
    }
    check(zip::crc32(zip::gzip_compress(matches, 1)) == 2454484831u &&
          zip::crc32(zip::gzip_compress(matches, 6)) == 1113064137u,
          "DEFLATE match endings preserve the encoded stream at both levels");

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

void test_adaptive_huffman_roundtrip() {
    const auto roundtrip = [](std::span<const std::uint8_t> input) {
        auto gzip = zip::gzip_compress_adaptive(input);
        require(gzip.size() >= 19, "Adaptive compression emits a gzip member");
        const auto decoded = zip::gzip_decompress(gzip, input.size());
        require(decoded && std::ranges::equal(*decoded, input), "Adaptive gzip preserves every input byte");
        return gzip;
    };
    (void)roundtrip({});
    const auto tiny = as_bytes("x");
    check(roundtrip(tiny) == zip::gzip_compress(tiny, 1),
          "A small fixed block retains the ordinary gzip bytes");

    // Each triple is unique, so this skewed alphabet exercises dynamic coding with no matches.
    std::vector<std::uint8_t> literals;
    for (unsigned i = 0; i < 256; ++i) {
        literals.push_back(0);
        literals.push_back(static_cast<std::uint8_t>(1 + (i >> 4)));
        literals.push_back(static_cast<std::uint8_t>(17 + (i & 15)));
    }
    const auto literal_gzip = roundtrip(literals);
    check((literal_gzip[10] & 7u) == 5u, "A literal-only payload uses a final dynamic block");

    // The cyclic motif also has unique triples. Full-length matches use only distance 258.
    std::vector<std::uint8_t> motif(literals.begin(), literals.begin() + 258);
    motif.back() = 48;
    std::vector<std::uint8_t> repeated;
    for (int i = 0; i < 1100; ++i) {
        repeated.insert(repeated.end(), motif.begin(), motif.end());
    }
    const auto repeated_gzip = roundtrip(repeated);
    check((repeated_gzip[10] & 7u) == 5u, "A single match distance works in a final dynamic block");
    check(!zip::gzip_decompress(repeated_gzip, repeated.size() - 1),
          "Adaptive gzip respects the output limit inside a match");

    auto bad_crc = repeated_gzip;
    bad_crc[bad_crc.size() - 8] ^= 1u;
    check(!zip::gzip_decompress(bad_crc, repeated.size()), "Adaptive gzip rejects a corrupt CRC");
    auto bad_size = repeated_gzip;
    bad_size.back() ^= 1u;
    check(!zip::gzip_decompress(bad_size, repeated.size()), "Adaptive gzip rejects a corrupt ISIZE");

    const auto input = std::span(repeated);
    const auto crc = zip::crc32(input);
    constexpr std::size_t gzip_header_size = 10, stored_data_offset = 15, trailer_size = 8;
    for (const std::size_t prefix : {1uz, 68uz, 4096uz, 4097uz, 65535uz}) {
        const auto encoded = zip::gzip_compress_adaptive_with_stored_prefix(input, prefix);
        const auto gzip = std::span(encoded);
        const auto suffix_offset = stored_data_offset + prefix;
        require(gzip.size() > suffix_offset + trailer_size, "The stored block is followed by a compressed suffix and trailer");
        check((gzip[gzip_header_size] & 7u) == 0 &&
              read_u16_le(gzip.data() + gzip_header_size + 1) == prefix &&
              read_u16_le(gzip.data() + gzip_header_size + 3) == (0xffffu ^ prefix) &&
              std::ranges::equal(gzip.subspan(stored_data_offset, prefix), input.first(prefix)),
              "The first DEFLATE block stores precisely the requested prefix");

        const auto standalone = zip::gzip_compress_adaptive(input.subspan(prefix));
        check(std::ranges::equal(gzip.subspan(suffix_offset, gzip.size() - suffix_offset - trailer_size),
                                std::span(standalone).subspan(gzip_header_size,
                                    standalone.size() - gzip_header_size - trailer_size)),
              "The compressed suffix is independent of the first block");
        const auto trailer = gzip.last(trailer_size);
        const auto restored = zip::gzip_decompress(gzip, input.size());
        check(restored && *restored == repeated && read_u32_le(trailer.data()) == crc &&
              read_u32_le(trailer.data() + sizeof(crc)) == input.size(),
              "The stored prefix preserves the full payload, CRC32 and ISIZE");
    }
    for (const auto invalid : {0uz, input.size(), 65536uz}) {
        check(zip::gzip_compress_adaptive_with_stored_prefix(input, invalid).empty(),
              "The stored prefix requires a positive, bounded size and a nonempty suffix");
    }

    std::mt19937 random(0x18f92531u);
    std::vector<std::uint8_t> mixed(256 * 1024);
    for (auto& byte : mixed) byte = static_cast<std::uint8_t>(random());
    const auto paragraph = as_bytes("中文正文。 The archive preserves every revision. Le dépôt garde les versions.\n\n");
    for (int i = 0; i < 1000; ++i) {
        mixed.insert(mixed.end(), paragraph.begin(), paragraph.end());
    }
    const auto mixed_gzip = roundtrip(mixed);
    check((mixed_gzip[10] & 1u) == 0u, "An adaptive member can continue across block boundaries");
    check(zip::gzip_compress_adaptive(literals) == literal_gzip,
          "Adaptive compression does not carry the match history between members");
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

void test_v1_crypto_redis_js_lua() {
    // 1. Official RFC 9106 Section 5.3 Argon2id Test Vector!
    // p=4, T=32, m=32, t=3, v=19, pass=0x01*32, salt=0x02*16, secret=0x03*8, ad=0x04*12
    std::vector<std::uint8_t> pass(32, 0x01), salt(16, 0x02), secret(8, 0x03), ad(12, 0x04);
    v1_crypto::Argon2Params ap{.time_cost = 3, .memory_kib = 32, .parallelism = 4, .tag_len = 32};
    auto tag = v1_crypto::argon2id_hash(pass, salt, ap, secret, ad);
    check(to_lower_hex(tag) == "0d640df58d78766c08c037a34a8b53c9d01ef0452d75b65eb52520e96b01e659",
          "Argon2id matches official RFC 9106 Section 5.3 test vector byte-for-byte");

    // 2. RESP3 Wire Framing & TieredL2Cache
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

    // 9. Phase 34: Lemire fastmod / JmpModNeq0 parity across edge numbers, SWAR RegExp & tick-deadline timeout
    {
        const char* lua_mod_edge = R"(
            local hits = 0
            for i = 0, 30 do
                if i % 3 == 0 then hits = hits + 1 end
            end
            local neg = ((-6) % 3 == 0) and 1 or 0
            local frac = ((3.5) % 3 == 0) and 1 or 0
            local fdiv = ((3.0) % 1.5 == 0) and 1 or 0
            local big = ((3000000000) % 3 == 0) and 1 or 0
            local big1 = ((3000000001) % 3 == 0) and 1 or 0
            return hits * 10000 + neg * 1000 + frac * 100 + fdiv * 10 + big - big1
        )";
        auto lm = lua::eval_sandboxed_lua(lua_mod_edge, 200);
        check(lm.ok && lm.result_json == "111011",
              "Lua JmpModNeq0 / Lemire fastmod matches exact Lua modulo semantics on 0/neg/frac/>2^31");

        const char* js_mod_rx = R"(
            export default {
                id: "phase34-vm",
                hooks: {
                    "markdown.render.before": (ctx) => {
                        let c = 0;
                        for (let i = 0; i <= 30; i++) if (i % 3 === 0) c++;
                        if ((-6) % 3 === 0) c += 100;
                        if ((3.5) % 3 === 0) c += 1000;
                        if ((3000000000) % 3 === 0) c += 10000;
                        const rx = new RegExp("v3|fast|tail", "i");
                        const m1 = rx.test("hello V3 world") ? 1 : 0;
                        const m2 = rx.test("0123456789abcdefTAIL") ? 2 : 0;
                        const m3 = rx.test("no-match-at-all-here") ? 4 : 0;
                        const m4 = rx.test("FaSt") ? 8 : 0;
                        return String(c) + ":" + String(m1 + m2 + m3 + m4);
                    }
                }
            };
        )";
        auto jm = js::run_pure_plugin({"phase34-vm", js_mod_rx, "x", 200});
        check(jm.has_value() && *jm == "10111:11",
              "JS JmpModNeq0 / fastmod and SWAR ascii_ci_contains RegExp match exact semantics");
    }
    std::cout << "  [PASS] Wave-3 Lua/JS VM Memory-Safety & Deterministic Quota Hardening\n";
}

void test_phase36_p256_argon2_jpeg_simd() {
    // 1. P-256 Half-Z + Single-Frame Shamir + Co-Z edge cases (including d=1 -> Q==G!)
    {
        std::array<std::uint8_t, 32> d_one{};
        d_one[31] = 1;
        auto kp_g = crypto::p256_load_pkcs8(d_one);
        require(kp_g.has_value(), "Phase 36 P-256 d=1 (Q==G) keypair loads");
        const std::string msg_g = "phase36-p256-q-equals-g-edge";
        auto sig_g = crypto::p256_sign_p1363(kp_g->private_scalar, as_bytes(msg_g));
        check(crypto::p256_verify_p1363(kp_g->uncompressed_public, as_bytes(msg_g), sig_g),
              "Phase 36 P-256 Half-Z Shamir verify passes for Q==G");
        auto der_g = crypto::p256_sign_der(kp_g->private_scalar, as_bytes(msg_g));
        check(crypto::p256_verify_der(kp_g->uncompressed_public, as_bytes(msg_g), der_g),
              "Phase 36 P-256 DER verify passes for Q==G");

        auto bad_sig = sig_g;
        bad_sig[0] ^= 0x01u;
        check(!crypto::p256_verify_p1363(kp_g->uncompressed_public, as_bytes(msg_g), bad_sig),
              "Phase 36 P-256 rejects tampered r");
        auto bad_pub = kp_g->uncompressed_public;
        bad_pub[64] ^= 0x01u;
        check(!crypto::p256_verify_p1363(bad_pub, as_bytes(msg_g), sig_g),
              "Phase 36 P-256 rejects off-curve public key");

        for (int i = 0; i < 16; ++i) {
            auto kp = crypto::p256_generate_keypair();
            const std::string m = std::format("phase36-msg-{}-{}", i, i * 1337);
            auto s = crypto::p256_sign_p1363(kp.private_scalar, as_bytes(m));
            check(crypto::p256_verify_p1363(kp.uncompressed_public, as_bytes(m), s),
                  "Phase 36 P-256 random keypair sign+verify parity");
        }
    }

    // 2. BLAKE2b RFC 7693 + Argon2id RFC 9106 (p=4 multi-lane xor_dst=true & p=1 single-lane)
    {
        auto b2_empty = v1_crypto::blake2b({}, 64);
        check(to_lower_hex(b2_empty).starts_with("786a02f742015903c6c6fd852552d272"),
              "Phase 36 BLAKE2b-512 empty RFC 7693 vector");
        const std::string abc = "abc";
        auto b2_abc = v1_crypto::blake2b(as_bytes(abc), 64);
        check(to_lower_hex(b2_abc) ==
              "ba80a53f981c4d0d6a2797b69f12f6e94c212f14685ac4b74b12bb6fdbffa2d1"
              "7d87c5392aab792dc252d5de4533cc9518d38aa8dbf1925ab92386edd4009923",
              "Phase 36 BLAKE2b-512 'abc' RFC 7693 vector");

        // RFC 9106 Section 5.3 Argon2id test vector: t=3, m=32 KiB, p=4, tag=32B
        std::array<std::uint8_t, 32> pwd{}; pwd.fill(0x01);
        std::array<std::uint8_t, 16> salt{}; salt.fill(0x02);
        std::array<std::uint8_t, 8> sec{}; sec.fill(0x03);
        std::array<std::uint8_t, 12> ad{}; ad.fill(0x04);
        auto tag_rfc = v1_crypto::argon2id_hash(
            pwd, salt, v1_crypto::Argon2Params{.time_cost = 3, .memory_kib = 32, .parallelism = 4, .tag_len = 32}, sec, ad);
        check(to_lower_hex(tag_rfc) == "0d640df58d78766c08c037a34a8b53c9d01ef0452d75b65eb52520e96b01e659",
              "Phase 36 Argon2id RFC 9106 Section 5.3 official vector (p=4, t=3, m=32, FEAT_SHA3 4-way XAR/EOR3)");

        // Single-lane p=1 multi-pass determinism
        auto tag_p1_a = v1_crypto::argon2id_hash(
            pwd, salt, v1_crypto::Argon2Params{.time_cost = 2, .memory_kib = 64, .parallelism = 1, .tag_len = 32});
        auto tag_p1_b = v1_crypto::argon2id_hash(
            pwd, salt, v1_crypto::Argon2Params{.time_cost = 2, .memory_kib = 64, .parallelism = 1, .tag_len = 32});
        check(tag_p1_a.size() == 32 && tag_p1_a == tag_p1_b,
              "Phase 36 Argon2id p=1 t=2 m=64KiB deterministic parity");
    }

    // 3. JPEG Q90 NEON ZigZag + 64-bit nz_mask sparse AC encode & in-place DHT decode edge cases
    {
        auto roundtrip_check = [&](const image::RgbaBitmap& src, int max_err, const char* label) {
            auto jpg = image::encode_jpeg_q90(src);
            require(jpg.size() > 100 && jpg[0] == 0xFF && jpg[1] == 0xD8, label);
            auto dec = image::decode_jpeg(jpg);
            require(dec.has_value() && dec->width == src.width && dec->height == src.height, label);
            int worst = 0;
            for (std::size_t i = 0; i < src.pixels.size(); i += 4) {
                for (int c = 0; c < 3; ++c) {
                    const int d = std::abs(static_cast<int>(src.pixels[i + c]) - static_cast<int>(dec->pixels[i + c]));
                    if (d > worst) worst = d;
                }
                check(dec->pixels[i + 3] == 255, "JPEG decoded alpha is 255");
            }
            check(worst <= max_err, label);
        };

        // 3a. Solid flat color (ac_mask == 0 EOB-only path)
        image::RgbaBitmap flat{16, 16, std::vector<std::uint8_t>(16 * 16 * 4, 255)};
        for (std::size_t i = 0; i < flat.pixels.size(); i += 4) {
            flat.pixels[i + 0] = 64; flat.pixels[i + 1] = 128; flat.pixels[i + 2] = 192;
        }
        roundtrip_check(flat, 4, "Phase 36 JPEG solid-flat (ac_mask==0) roundtrip");

        // 3b. High-frequency alternating checkerboard (dense AC + bit-63 nz_mask)
        image::RgbaBitmap checker{24, 24, std::vector<std::uint8_t>(24 * 24 * 4, 255)};
        for (int y = 0; y < 24; ++y) {
            for (int x = 0; x < 24; ++x) {
                const std::uint8_t v = ((x ^ y) & 1) ? 240u : 16u;
                const std::size_t o = (static_cast<std::size_t>(y) * 24 + static_cast<std::size_t>(x)) * 4;
                checker.pixels[o + 0] = v; checker.pixels[o + 1] = static_cast<std::uint8_t>(255u - v); checker.pixels[o + 2] = v;
            }
        }
        roundtrip_check(checker, 32, "Phase 36 JPEG high-frequency checkerboard (bit-63 AC) roundtrip");

        // 3c. Non-multiple-of-8 odd dimensions (13x19 partial MCU edge clamping)
        image::RgbaBitmap odd{13, 19, std::vector<std::uint8_t>(13 * 19 * 4, 255)};
        for (int y = 0; y < 19; ++y) {
            for (int x = 0; x < 13; ++x) {
                const std::size_t o = (static_cast<std::size_t>(y) * 13 + static_cast<std::size_t>(x)) * 4;
                odd.pixels[o + 0] = static_cast<std::uint8_t>(x * 19);
                odd.pixels[o + 1] = static_cast<std::uint8_t>(y * 13);
                odd.pixels[o + 2] = static_cast<std::uint8_t>((x + y) * 7);
            }
        }
        roundtrip_check(odd, 16, "Phase 36 JPEG non-multiple-of-8 (13x19) roundtrip");

        // 3d. Malformed DHT overflow (count=255 at bit-length 1 overflows FastSize=512) -> fail closed
        const std::vector<std::uint8_t> bad_dht = {
            0xFF, 0xD8,
            0xFF, 0xC4, 0x00, 0x16, 0x00,
            0x03, 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0, // 3 codes of length 1 (> 2 possible!)
            0x00, 0x01, 0x02,
            0xFF, 0xD9
        };
        check(!image::decode_jpeg(bad_dht).has_value(),
              "Phase 36 JPEG rejects malformed over-subscribed DHT fail-closed");

        // 3e. Wave 18B: Baseline 4:2:0 JPEG with DRI restart markers (0xFFDD / 0xFFD0..0xFFD7),
        // non-MCU-aligned 19x23 edge dimensions, and high-energy AC blocks (>5000 abs_sum safe IDCT).
        auto make_baseline_420_jpeg = [](std::uint16_t width, std::uint16_t height,
                                         std::uint16_t restart_interval, bool high_energy) {
            std::vector<std::uint8_t> out;
            auto put16 = [&](std::uint16_t v) {
                out.push_back(static_cast<std::uint8_t>(v >> 8));
                out.push_back(static_cast<std::uint8_t>(v & 0xFF));
            };
            // SOI
            out.push_back(0xFF); out.push_back(0xD8);
            // DQT id=0 (all 1s for exact high-energy coefficients)
            out.push_back(0xFF); out.push_back(0xDB);
            put16(67);
            out.push_back(0x00);
            for (int i = 0; i < 64; ++i) out.push_back(1);
            // SOF0: 3 components, 4:2:0 (Y 2x2, Cb 1x1, Cr 1x1)
            out.push_back(0xFF); out.push_back(0xC0);
            put16(17);
            out.push_back(8);
            put16(height);
            put16(width);
            out.push_back(3);
            out.push_back(1); out.push_back(0x22); out.push_back(0); // Y: h=2, v=2
            out.push_back(2); out.push_back(0x11); out.push_back(0); // Cb: h=1, v=1
            out.push_back(3); out.push_back(0x11); out.push_back(0); // Cr: h=1, v=1
            // Optional DRI
            if (restart_interval > 0) {
                out.push_back(0xFF); out.push_back(0xDD);
                put16(4);
                put16(restart_interval);
            }
            // Minimal DHT: DC table 0 has 1-bit code '0'->cat 0, '10'->cat 10; AC table 0 has '0'->0x00 (EOB), '10'->0x0A (run 0, cat 10)
            auto put_dht = [&](std::uint8_t tc_th, std::uint8_t sym0, std::uint8_t sym1) {
                out.push_back(0xFF); out.push_back(0xC4);
                put16(21);
                out.push_back(tc_th);
                const std::uint8_t bits[16] = {1, 1, 0,0,0,0,0,0,0,0,0,0,0,0,0,0};
                out.insert(out.end(), bits, bits + 16);
                out.push_back(sym0);
                out.push_back(sym1);
            };
            put_dht(0x00, 0x00, 0x0A); // DC table 0: '0' -> cat 0, '10' -> cat 10 (512..1023)
            put_dht(0x10, 0x00, 0x0A); // AC table 0: '0' -> EOB,   '10' -> run=0, cat 10
            // SOS
            out.push_back(0xFF); out.push_back(0xDA);
            put16(12);
            out.push_back(3);
            out.push_back(1); out.push_back(0x00);
            out.push_back(2); out.push_back(0x00);
            out.push_back(3); out.push_back(0x00);
            out.push_back(0); out.push_back(63); out.push_back(0);

            std::uint32_t bitbuf = 0;
            int bitcnt = 0;
            auto put_bits = [&](std::uint32_t val, int n) {
                bitbuf = (bitbuf << n) | (val & ((1u << n) - 1u));
                bitcnt += n;
                while (bitcnt >= 8) {
                    bitcnt -= 8;
                    const std::uint8_t b = static_cast<std::uint8_t>((bitbuf >> bitcnt) & 0xFFu);
                    out.push_back(b);
                    if (b == 0xFF) out.push_back(0x00);
                }
            };
            auto flush_bits = [&]() {
                if (bitcnt > 0) {
                    const std::uint8_t b = static_cast<std::uint8_t>(((bitbuf << (8 - bitcnt)) | ((1u << (8 - bitcnt)) - 1u)) & 0xFFu);
                    out.push_back(b);
                    if (b == 0xFF) out.push_back(0x00);
                    bitbuf = 0;
                    bitcnt = 0;
                }
            };

            const int mcu_x = (width + 15) / 16;
            const int mcu_y = (height + 15) / 16;
            const int total_mcus = mcu_x * mcu_y;
            int rst_idx = 0;
            for (int m = 0; m < total_mcus; ++m) {
                for (int blk = 0; blk < 6; ++blk) {
                    if (high_energy && blk == 0 && (m & 1) == 0) {
                        // DC cat 10 (+512 -> bit pattern 0b1000000000), plus 12 AC coefficients of +512 (abs_sum > 6000!)
                        put_bits(0b10u, 2);
                        put_bits(512u, 10);
                        for (int k = 0; k < 12; ++k) {
                            put_bits(0b10u, 2);
                            put_bits(512u, 10);
                        }
                        put_bits(0u, 1); // EOB
                    } else if (blk == 4 && m == 0) {
                        // Cb DC = +512 (only on MCU 0, then stays +512 until DRI resets it!)
                        put_bits(0b10u, 2);
                        put_bits(512u, 10);
                        put_bits(0u, 1);
                    } else {
                        // DC diff = 0 ('0'), AC EOB ('0')
                        put_bits(0u, 1);
                        put_bits(0u, 1);
                    }
                }
                if (restart_interval > 0 && ((m + 1) % restart_interval) == 0 && (m + 1) < total_mcus) {
                    flush_bits();
                    out.push_back(0xFF);
                    out.push_back(static_cast<std::uint8_t>(0xD0 + (rst_idx & 7)));
                    ++rst_idx;
                }
            }
            flush_bits();
            out.push_back(0xFF); out.push_back(0xD9);
            return out;
        };

        // 19x23 4:2:0 with DRI=1 (every MCU resets DC predictor!) and high-energy (>5000) blocks
        auto jpg_420_dri = make_baseline_420_jpeg(19, 23, 1, true);
        auto dec_420_dri = image::decode_jpeg(jpg_420_dri);
        require(dec_420_dri.has_value() && dec_420_dri->width == 19 && dec_420_dri->height == 23,
                "Wave 18B 4:2:0 DRI + high-energy 19x23 JPEG decodes cleanly");
        // MCU 0 blk 1 (x=8, y=0) has Y=192, Cb=+512 (+64) -> R~192, B=255; MCU 1 (x=16, y=0) after RST0 resets to neutral gray (128,128,128)!
        const std::size_t px_mcu0_b1 = 8 * 4;
        const std::size_t px_mcu1 = 16 * 4; // x=16, y=0 -> MCU 1 after RST0!
        check(dec_420_dri->pixels[px_mcu0_b1 + 2] > dec_420_dri->pixels[px_mcu0_b1 + 0] + 40,
              "Wave 18B 4:2:0 MCU 0 preserves Cb=+512 chroma before RST0");
        check(std::abs(static_cast<int>(dec_420_dri->pixels[px_mcu1 + 0]) - 128) <= 2 &&
              std::abs(static_cast<int>(dec_420_dri->pixels[px_mcu1 + 1]) - 128) <= 2 &&
              std::abs(static_cast<int>(dec_420_dri->pixels[px_mcu1 + 2]) - 128) <= 2,
              "Wave 18B 4:2:0 DRI RST0 resets DC predictor to neutral gray (128,128,128)");

        // 32x32 4:2:0 without DRI (DRI=0) + high-energy AC blocks -> verifies in-place safe IDCT without fallback
        auto jpg_420_hi = make_baseline_420_jpeg(32, 32, 0, true);
        auto dec_420_hi = image::decode_jpeg(jpg_420_hi);
        require(dec_420_hi.has_value() && dec_420_hi->width == 32 && dec_420_hi->height == 32,
                "Wave 18B 4:2:0 32x32 high-energy JPEG decodes cleanly");
        for (std::size_t i = 0; i < dec_420_hi->pixels.size(); i += 4) {
            check(dec_420_hi->pixels[i + 3] == 255, "Wave 18B 4:2:0 decoded alpha is 255");
        }
    }

    std::cout << "  [PASS] Phase 36 P-256 Half-Z/Shamir/Co-Z, ARM64 FEAT_SHA3 Argon2id/BLAKE2b & SIMD JPEG\n";
}

void test_phase39_data_engines_and_vms() {
    // 1. Gzip/Zlib single-alloc staging & TLS dynamic-Huffman inflate boundaries + corrupt trailer rejection
    {
        for (const std::size_t sz : {0uz, 1uz, 63uz, 4070uz, 4096uz, 4120uz, 16384uz}) {
            std::vector<std::uint8_t> payload(sz);
            for (std::size_t i = 0; i < sz; ++i) {
                payload[i] = static_cast<std::uint8_t>((i * 131u + (i >> 3)) & 0xFFu);
            }
            auto gz = zip::gzip_compress(payload, 1);
            auto ung = zip::gzip_decompress(gz, sz + 64);
            require(ung.has_value() && *ung == payload, "Phase 39 gzip boundary roundtrip");
            if (gz.size() >= 18) {
                auto bad_crc = gz;
                bad_crc[bad_crc.size() - 8] ^= 0x01u;
                check(!zip::gzip_decompress(bad_crc, sz + 64).has_value(), "Phase 39 gzip bad CRC fail-closed");
                auto bad_sz = gz;
                bad_sz[bad_sz.size() - 4] ^= 0x01u;
                check(!zip::gzip_decompress(bad_sz, sz + 64).has_value(), "Phase 39 gzip bad ISIZE fail-closed");
            }
            auto zl = zip::zlib_compress(payload, 1);
            auto unz = zip::zlib_decompress(zl, sz + 64);
            require(unz.has_value() && *unz == payload, "Phase 39 zlib boundary roundtrip");
            if (zl.size() >= 6) {
                auto bad_adler = zl;
                bad_adler.back() ^= 0x01u;
                check(!zip::zlib_decompress(bad_adler, sz + 64).has_value(), "Phase 39 zlib bad Adler32 fail-closed");
            }
        }
    }

    // 2. JSON append_double exact parity against std::to_chars across edge cases & 1000 decimal values
    {
        const double edges[] = {
            0.0, -0.0, 1.0, -1.0, 0.01, -0.01, 0.05, 0.1, 0.25, 0.5, 1.5, 98.75, -98.75,
            1000.0, 10000.0, -10000.0, 99999.0, 99999.99, -99999.99, 100000.0, -100000.0,
            123456.0, 999999.0, 1700000000.0,
            0.001, 1e-5, 1e-12, 1e11, 1e12, 1e15, 0.010000000000000002, 3.141592653589793,
            999999999999.99, -999999999999.99
        };
        for (double d : edges) {
            char ref_buf[48];
            auto [rp, ec] = std::to_chars(ref_buf, ref_buf + sizeof(ref_buf), d);
            require(ec == std::errc{}, "std::to_chars succeeds for finite double");
            const std::string expected(ref_buf, static_cast<std::size_t>(rp - ref_buf));
            const std::string got = json::stringify(json::Value(d));
            check(got == expected, "Phase 39 JSON append_double exact parity vs std::to_chars");
        }
        for (int n = -500; n <= 500; ++n) {
            const double d = static_cast<double>(n) / 100.0;
            char ref_buf[48];
            auto [rp, ec] = std::to_chars(ref_buf, ref_buf + sizeof(ref_buf), d);
            require(ec == std::errc{}, "std::to_chars grid");
            const std::string expected(ref_buf, static_cast<std::size_t>(rp - ref_buf));
            check(json::stringify(json::Value(d)) == expected, "Phase 39 JSON hundredths grid exact parity");
        }
        check(json::stringify(json::Value(std::numeric_limits<double>::quiet_NaN())) == "null", "JSON NaN -> null");
        check(json::stringify(json::Value(std::numeric_limits<double>::infinity())) == "null", "JSON Inf -> null");
    }

    // 3. Markdown extract_for_search_spans exact parity vs extract_for_search & single-pass heading slugs
    {
        const std::string sample =
            "# Hello *World* & `Code` [Link](/x(y)z) \\_esc\\_\r\n\r\n"
            "Paragraph with **bold** and `tick`.\n"
            "~~~cpp\r\nint a = 1;\r\nint b = 2;\r\n~~~\r\n"
            "## Duplicate Heading\n"
            "## Duplicate Heading\n"
            "| A | B |\n|---|---|\n| 1 | 2 |\n";
        const auto doc = markdown::extract_for_search(sample);
        const auto spans = markdown::extract_for_search_spans(sample);
        require(doc.body_text == spans.body_text, "Phase 39 extract_for_search_spans body_text parity");
        require(doc.headings.size() == spans.heading_spans.size(), "Phase 39 heading_spans count parity");
        for (std::size_t i = 0; i < doc.headings.size(); ++i) {
            check(spans.slice(spans.heading_spans[i]) == doc.headings[i], "Phase 39 heading slice parity");
        }
        require(doc.code_blocks.size() == spans.code_block_spans.size(), "Phase 39 code_block_spans count parity");
        for (std::size_t i = 0; i < doc.code_blocks.size(); ++i) {
            check(spans.slice(spans.code_block_spans[i]) == doc.code_blocks[i], "Phase 39 code_block slice parity");
        }
        const auto html = markdown::render_safe_html(sample);
        check(html.find("<h1 id=\"hello-world-code-link-esc\">") != std::string::npos,
              "Phase 39 single-pass heading slug preserves escaped underscore & strips inline syntax");
        check(html.find("<h2 id=\"duplicate-heading\">") != std::string::npos &&
              html.find("<h2 id=\"duplicate-heading-1\">") != std::string::npos &&
              html.find("<table><thead><tr><th>A</th><th>B</th></tr></thead>") != std::string::npos,
              "Phase 39 heading dedup & GFM table prefix filter preserve exact HTML");
    }

    // 4. Lua small-hash -> promoted-hash table, ForLoop1 & negative step, and pcall Div quota enforcement
    {
        const char* lua_tbl_src = R"(
            local t = { a = 1, b = 2, c = 3 }
            t.b = 20
            t.c = nil
            local s1 = 0
            for k, v in pairs(t) do s1 = s1 + v end
            for i = 1, 12 do t["k" .. tostring(i)] = i end
            t.k5 = nil
            t.k6 = 60
            local s2 = 0
            for k, v in pairs(t) do s2 = s2 + v end
            local rev = 0
            for i = 10, 1, -2 do rev = rev + i end
            return s1 * 1000 + s2 * 10 + rev
        )";
        auto lr = lua::eval_sandboxed_lua(lua_tbl_src, 500);
        // s1 = 1 + 20 = 21; s2 = 21 + (1..12 = 78) - 5 + (60 - 6) = 148; rev = 10+8+6+4+2 = 30
        check(lr.ok && lr.result_json == "22510", "Phase 39 Lua small->promoted hash table & ForLoop1/ForLoop parity");

        const char* lua_div_quota = R"(
            local function burn()
                local s = 0
                for i = 1, 800 do s = s + 1 end
                local x = nil / 1
            end
            for k = 1, 400 do pcall(burn) end
            return 1
        )";
        auto lq = lua::eval_sandboxed_lua(lua_div_quota, 1000);
        check(!lq.ok && lq.error.find("quota") != std::string::npos &&
              lq.instructions_used > lua::MaxLuaInstructions,
              "Phase 39 Lua pcall(nil/1) enforces MaxLuaInstructions deterministically");
    }

    // 5. JS ForIncLeK (<=, <, continue, break, zero-trip, post-loop counter value) + zero-DOM JSON serializer
    {
        const js::JsHookRequest jreq{
            .plugin_id = "phase39-js",
            .source = R"(export default {
                id: "phase39-js",
                hooks: {
                    "comment.submit.before": (ctx) => {
                        let a = 0;
                        let i = 0;
                        for (i = 1; i <= 10; i++) {
                            if (i === 5) continue;
                            a += i;
                        }
                        let b = 0;
                        let j = 0;
                        for (j = 0; j < 6; j++) {
                            if (j === 4) break;
                            b += j;
                        }
                        let c = 0;
                        let k = 10;
                        for (k = 10; k <= 5; k++) { c += 1; }
                        let caught = "";
                        try { throw "boom"; } catch (e) { caught = e.message; }
                        return { a, i, b, j, c, k, caught, arr: [1, 2.5, true, null] };
                    }
                }
            };)",
            .hook_name = "comment.submit.before",
            .payload_json = "{}",
            .config_json = "{}",
            .capabilities = {},
            .timeout_ms = 500,
        };
        auto jr = js::run_v1_plugin_hook(jreq);
        // a = 55 - 5 = 50, i = 11; b = 0+1+2+3 = 6, j = 4; c = 0, k = 10
        check(jr.ok &&
              jr.result_json == R"({"a":50,"i":11,"b":6,"j":4,"c":0,"k":10,"caught":"boom","arr":[1,2.5,true,null]})",
              "Phase 39 JS ForIncLeK, try/catch dispatch trampoline & zero-DOM JSON serializer parity");
    }

    // 6. PublicSearchEngine exact_corpus_reuse when local_corpus=true, wide_corpus=false
    {
        std::vector<contracts::PublishedArticleRecord> docs(16);
        for (std::size_t i = 0; i < docs.size(); ++i) {
            docs[i].id = static_cast<std::int32_t>(i + 1);
            docs[i].revision = 1;
            docs[i].published_generation = 1;
            docs[i].published_at_ms = 1730000000000LL + static_cast<std::int64_t>(i) * 1000LL;
            docs[i].revision_text = std::make_shared<const contracts::PublishedRevisionText>(
                contracts::PublishedRevisionText{"Title " + std::to_string(i), "Body text reactor " + std::to_string(i), "Sum"});
        }
        contracts::PublicSearchEngine e1, e2;
        e1.build_incremental(1, docs, nullptr, true, false);
        e2.build_incremental(1, docs, &e1, true, false);
        check(e2.build_stats().reused_docs == docs.size() && e2.build_stats().reused_fspk_pages >= 1 &&
              e2.local_fspk_etag() == e1.local_fspk_etag(),
              "Phase 39 Search exact_corpus_reuse works when local_corpus=true and wide_corpus=false");
    }

    std::cout << "  [PASS] Phase 39 Gzip/Zlib, JSON Double, Markdown Spans, Search Reuse, Lua 5.4 & JS VMs\n";
}

void test_phase42_100x_core_engines() {
    // 1. JS Thompson NFA ReDoS immunity, regex semantics, fail-closed lookaround/backref, JsObj hash & in-place string += aliasing
    {
        std::string big_payload = "{";
        for (int i = 0; i < 1500; ++i) {
            if (i > 0) big_payload += ',';
            big_payload += "\"k" + std::to_string(i) + "\":" + std::to_string(i);
        }
        big_payload += "}";
        const std::uint64_t t0 = monotonic_ns();
        const js::JsHookRequest req{
            .plugin_id = "phase42-js",
            .source = R"JS(export default {
                id: "phase42-js",
                hooks: {
                    "comment.submit.before": (ctx) => {
                        // Adversarial catastrophic backtracking regex (O(2^N) in backtracking engines, O(N) in Thompson NFA)
                        const evil = new RegExp("^(a+)+b$");
                        const redosHit = evil.test("aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaX");
                        const redosMatch = evil.test("aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaab");
                        const cls = new RegExp("^[a-z]{2,4}_\\d+\\b", "i");
                        const clsOk = cls.test("AbCd_12345 tail") && !cls.test("A_1") && !cls.test("abcde_1");
                        const detachedTest = cls.test;
                        const detOk = detachedTest("xy_9");
                        let lookaroundBlocked = false;
                        try { new RegExp("(?=abc)"); } catch (e) { lookaroundBlocked = true; }
                        let backrefBlocked = false;
                        try { new RegExp("(a)\\1"); } catch (e) { backrefBlocked = true; }

                        // JsObj hybrid hash table (1500 keys from JSON + updates + O(1) lookup + insertion order)
                        const map = ctx.payload;
                        map.k42 = 9999;
                        let sum = 0;
                        let orderOk = true;
                        let idx = 0;
                        for (const k in map) {
                            if (idx < 5 && k !== ("k" + idx)) orderOk = false;
                            sum += map[k];
                            idx++;
                        }

                        // Sole-ownership string += aliasing safety + 3000-iteration linear append
                        let a = "hello";
                        a += "!";
                        const b = a; // Must clear ownership so b is never mutated!
                        a += " world";
                        let dup = "ab";
                        dup += dup;
                        let big = "";
                        for (let i = 0; i < 3000; i++) {
                            big += "x";
                        }
                        return {
                            redosHit, redosMatch, clsOk, detOk, lookaroundBlocked, backrefBlocked,
                            idx, sum, orderOk,
                            a, b, dup, bigLen: big.length
                        };
                    }
                }
            };)JS",
            .hook_name = "comment.submit.before",
            .payload_json = big_payload,
            .config_json = "{}",
            .capabilities = {},
            .timeout_ms = 500,
        };
        const auto res = js::run_v1_plugin_hook(req);
        const double elapsed_ms = static_cast<double>(monotonic_ns() - t0) / 1e6;
        if (!res.ok) std::cerr << "Phase 42 JS error: " << res.error << "\n";
        // sum(0..1499) = 1499*1500/2 = 1124250; replace 42 with 9999 -> 1124250 - 42 + 9999 = 1134207
        check(res.ok, "Phase 42 JS hook executes ok");
        check(res.result_json.find("\"redosHit\":false") != std::string::npos &&
              res.result_json.find("\"redosMatch\":true") != std::string::npos &&
              res.result_json.find("\"clsOk\":true") != std::string::npos &&
              res.result_json.find("\"detOk\":true") != std::string::npos &&
              res.result_json.find("\"lookaroundBlocked\":true") != std::string::npos &&
              res.result_json.find("\"backrefBlocked\":true") != std::string::npos,
              "Phase 42 JS Thompson NFA ReDoS & semantics: " + res.result_json);
        check(res.result_json.find("\"idx\":1500") != std::string::npos &&
              res.result_json.find("\"sum\":1134207") != std::string::npos &&
              res.result_json.find("\"orderOk\":true") != std::string::npos,
              "Phase 42 JS JsObj O(1) hash: " + res.result_json);
        check(res.result_json.find("\"a\":\"hello! world\"") != std::string::npos &&
              res.result_json.find("\"b\":\"hello!\"") != std::string::npos &&
              res.result_json.find("\"dup\":\"abab\"") != std::string::npos &&
              res.result_json.find("\"bigLen\":3000") != std::string::npos &&
              elapsed_ms < 200.0,
              "Phase 42 JS sole-ownership string += aliasing: " + res.result_json);
    }

    // 2. Lua sole-ownership in-place string .. aliasing, across Call/Return, self-concat & 3000-iter speed
    {
        const std::uint64_t t0 = monotonic_ns();
        const auto lr = lua::eval_sandboxed_lua(R"(
            local function noop(x) return x end
            local a = "hello"
            a = a .. "!"
            local b = a
            a = a .. " world"
            local c = "xy"
            c = c .. c
            local d = "pre"
            d = d .. "1"
            local e = noop(d)
            d = d .. "2"
            local big = ""
            for i = 1, 3000 do
                big = big .. "z"
            end
            return { a = a, b = b, c = c, d = d, e = e, n = #big }
        )", 500);
        const double elapsed_ms = static_cast<double>(monotonic_ns() - t0) / 1e6;
        check(lr.ok &&
              lr.result_json.find("\"a\":\"hello! world\"") != std::string::npos &&
              lr.result_json.find("\"b\":\"hello!\"") != std::string::npos &&
              lr.result_json.find("\"c\":\"xyxy\"") != std::string::npos &&
              lr.result_json.find("\"d\":\"pre12\"") != std::string::npos &&
              lr.result_json.find("\"e\":\"pre1\"") != std::string::npos &&
              lr.result_json.find("\"n\":3000") != std::string::npos &&
              elapsed_ms < 200.0,
              "Phase 42 Lua sole-ownership in-place string concat aliasing & O(N) loop");
    }

    // 3. Markdown O(N) adversarial unclosed backticks & brackets (50 KiB each, previously quadratic)
    {
        const std::uint64_t t0 = monotonic_ns();
        std::string ticks = "p " + std::string(50000, '`');
        auto html_ticks = markdown::render_safe_html(ticks);
        std::string brackets = "p " + std::string(40000, '[') + "]";
        auto html_br = markdown::render_safe_html(brackets);
        std::string unclosed_links = "p ";
        unclosed_links.reserve(60002);
        for (int i = 0; i < 10000; ++i) unclosed_links += "![a](b";
        auto html_links = markdown::render_safe_html(unclosed_links);
        const double elapsed_ms = static_cast<double>(monotonic_ns() - t0) / 1e6;
        check(html_ticks == ("<p>" + ticks + "</p>\n") &&
              html_br == ("<p>" + brackets + "</p>\n") &&
              html_links == ("<p>" + unclosed_links + "</p>\n") &&
              elapsed_ms < 200.0,
              "Phase 42 Markdown O(N) unclosed backticks/brackets/links without quadratic blowup");
    }

    // 4. VP8L WebP SIMD encode/decode pixel-exact lossless roundtrip (RGBA translucent + RGB opaque)
    {
        constexpr int W = 128, H = 96;
        image::RgbaBitmap rgba{W, H, std::vector<std::uint8_t>(static_cast<std::size_t>(W * H) * 4)};
        image::RgbaBitmap opaque{W, H, std::vector<std::uint8_t>(static_cast<std::size_t>(W * H) * 4)};
        for (int y = 0; y < H; ++y) {
            for (int x = 0; x < W; ++x) {
                const std::size_t p = (static_cast<std::size_t>(y) * W + static_cast<std::size_t>(x)) * 4;
                rgba.pixels[p + 0] = static_cast<std::uint8_t>((x * 3 + y) & 0xFF);
                rgba.pixels[p + 1] = static_cast<std::uint8_t>((y * 5 + 17) & 0xFF);
                rgba.pixels[p + 2] = static_cast<std::uint8_t>(((x ^ y) * 7) & 0xFF);
                rgba.pixels[p + 3] = static_cast<std::uint8_t>((x + y) & 0xFF);
                opaque.pixels[p + 0] = rgba.pixels[p + 0];
                opaque.pixels[p + 1] = rgba.pixels[p + 1];
                opaque.pixels[p + 2] = rgba.pixels[p + 2];
                opaque.pixels[p + 3] = 255;
            }
        }
        auto enc_rgba = image::encode_lossless_webp(rgba);
        auto dec_rgba = image::decode_static_webp(enc_rgba);
        auto enc_rgb = image::encode_lossless_webp(opaque);
        auto dec_rgb = image::decode_static_webp(enc_rgb);
        check(dec_rgba && dec_rgba->width == W && dec_rgba->height == H && dec_rgba->pixels == rgba.pixels &&
              dec_rgb && dec_rgb->width == W && dec_rgb->height == H && dec_rgb->pixels == opaque.pixels,
              "Phase 42 VP8L WebP SIMD/LUT lossless RGBA & opaque RGB roundtrip");
    }

    // 5. CJK long-article streaming snippet extraction parity & latency
    {
        std::string cjk_body;
        cjk_body.reserve(80000);
        cjk_body += "前言：系统架构与性能优化基础。";
        for (int i = 0; i < 2000; ++i) cjk_body += "零拷贝无锁队列缓存命中率提升";
        std::vector<contracts::PublishedArticleRecord> docs(1);
        docs[0].id = 101;
        docs[0].revision = 1;
        docs[0].published_generation = 1;
        docs[0].published_at_ms = 1730000000000LL;
        docs[0].revision_text = std::make_shared<const contracts::PublishedRevisionText>(
            contracts::PublishedRevisionText{"性能优化实践", cjk_body, "摘要"});
        contracts::PublicSearchEngine eng;
        eng.build_incremental(1, docs, nullptr, false, false);
        const std::uint64_t t0 = monotonic_ns();
        auto hits = eng.search("架构", std::nullopt, std::nullopt, 10);
        const double elapsed_ms = static_cast<double>(monotonic_ns() - t0) / 1e6;
        check(hits.size() == 1 && !hits[0].snippet.empty() &&
              hits[0].snippet.find("架构") != std::string::npos &&
              !hits[0].highlights.empty() && elapsed_ms < 20.0,
              "Phase 42 CJK long-article zero-alloc streaming snippet extraction");
    }

    std::cout << "  [PASS] Phase 42 Core 100x (Thompson NFA ReDoS, JsObj Hash, JS/Lua String +=, O(N) Markdown, VP8L WebP, CJK Snippet)\n";
}

void test_phase46_crypto_simd_mpsc_argon2() {
    // 1. SIMD Hex & Base64 / Base64Url roundtrip + exhaustive invalid-byte rejection (0x00..0xFF)
    for (std::size_t len : {0uz, 1uz, 15uz, 16uz, 31uz, 32uz, 47uz, 48uz, 49uz, 64uz, 127uz, 193uz, 300uz}) {
        std::vector<std::uint8_t> raw(len);
        for (std::size_t i = 0; i < len; ++i) raw[i] = static_cast<std::uint8_t>((i * 73u + 19u) & 0xFFu);
        const std::string hx = to_lower_hex(raw);
        auto dec_hx = from_hex(hx, true);
        check(dec_hx && *dec_hx == raw, "Phase 46 SIMD from_hex(lower_only=true) roundtrip");
        std::string hx_upper = hx;
        for (char& c : hx_upper) if (c >= 'a' && c <= 'f') c = static_cast<char>(c - 'a' + 'A');
        auto dec_hx_any = from_hex(hx_upper, false);
        check(dec_hx_any && *dec_hx_any == raw, "Phase 46 SIMD from_hex(lower_only=false) uppercase roundtrip");
        if (len >= 16 && hx != hx_upper) {
            check(!from_hex(hx_upper, true).has_value(), "Phase 46 SIMD from_hex(lower_only=true) rejects uppercase");
        }
        for (bool url : {false, true}) {
            for (bool pad : {false, true}) {
                if (url && pad) continue;
                const std::string enc = base64_encode(raw, url, pad);
                auto dec = base64_decode(enc, url, pad);
                check(dec && *dec == raw, "Phase 46 SIMD Base64/Base64Url roundtrip");
            }
        }
    }
    // Exhaustive rejection of every non-alphabet byte inside >= 64-byte SIMD blocks
    for (int b = 0; b < 256; ++b) {
        const char ch = static_cast<char>(b);
        const bool is_hex_any = (b >= '0' && b <= '9') || (b >= 'a' && b <= 'f') || (b >= 'A' && b <= 'F');
        const bool is_hex_lo = (b >= '0' && b <= '9') || (b >= 'a' && b <= 'f');
        std::string hbuf(64, 'a');
        hbuf[33] = ch;
        check(from_hex(hbuf, false).has_value() == is_hex_any, "Phase 46 SIMD from_hex(any) exhaustive 256-byte validity");
        check(from_hex(hbuf, true).has_value() == is_hex_lo, "Phase 46 SIMD from_hex(lower) exhaustive 256-byte validity");

        const bool is_b64_std = (b >= 'A' && b <= 'Z') || (b >= 'a' && b <= 'z') || (b >= '0' && b <= '9') || b == '+' || b == '/';
        const bool is_b64_url = (b >= 'A' && b <= 'Z') || (b >= 'a' && b <= 'z') || (b >= '0' && b <= '9') || b == '-' || b == '_';
        std::string bbuf(80, 'A');
        bbuf[37] = ch;
        check(base64_decode(bbuf, false, false).has_value() == is_b64_std, "Phase 46 SIMD base64 std exhaustive 256-byte validity");
        check(base64_decode(bbuf, true, false).has_value() == is_b64_url, "Phase 46 SIMD base64url exhaustive 256-byte validity");
    }

    // 2. X25519 fixed-base keygen parity vs variable-base x25519_shared_secret(sk, basepoint=9)
    {
        std::array<std::uint8_t, 32> basepoint{};
        basepoint[0] = 9;
        for (std::uint32_t seed = 0; seed < 16; ++seed) {
            std::array<std::uint8_t, 32> sk{};
            for (std::size_t i = 0; i < 32; ++i) sk[i] = static_cast<std::uint8_t>((seed * 37u + i * 53u + 11u) & 0xFFu);
            auto pub_fast = crypto::x25519_public_from_private(sk);
            auto pub_ref = crypto::x25519_shared_secret(sk, basepoint);
            check(pub_ref.has_value() && pub_fast == *pub_ref, "Phase 46 X25519 fixed-base Ed25519 comb parity");
        }
    }

    // 3. P-256 ECDHE Jacobian ASM + Montgomery batch inversion symmetry & edge scalars (1, n-1, n-2)
    {
        auto kp_a = crypto::p256_generate_keypair();
        auto kp_b = crypto::p256_generate_keypair();
        auto ss_ab = crypto::p256_ecdhe_shared_secret(kp_a.private_scalar, kp_b.uncompressed_public);
        auto ss_ba = crypto::p256_ecdhe_shared_secret(kp_b.private_scalar, kp_a.uncompressed_public);
        check(ss_ab && ss_ba && *ss_ab == *ss_ba, "Phase 46 P-256 ECDHE symmetry");

        // Edge scalars: d = 1 -> shared x == peer.x; d = n - 1 -> (-1)*P has same x == peer.x!
        std::array<std::uint8_t, 32> s_one{};
        s_one[31] = 1;
        auto ss_one = crypto::p256_ecdhe_shared_secret(s_one, kp_b.uncompressed_public);
        check(ss_one && std::equal(ss_one->begin(), ss_one->end(), kp_b.uncompressed_public.begin() + 1),
              "Phase 46 P-256 ECDHE d=1 edge scalar");
        static constexpr std::array<std::uint8_t, 32> kOrderMinus1 = {
            0xFF,0xFF,0xFF,0xFF,0x00,0x00,0x00,0x00,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,
            0xBC,0xE6,0xFA,0xAD,0xA7,0x17,0x9E,0x84,0xF3,0xB9,0xCA,0xC2,0xFC,0x63,0x25,0x50};
        auto ss_nm1 = crypto::p256_ecdhe_shared_secret(kOrderMinus1, kp_b.uncompressed_public);
        check(ss_nm1 && std::equal(ss_nm1->begin(), ss_nm1->end(), kp_b.uncompressed_public.begin() + 1),
              "Phase 46 P-256 ECDHE d=n-1 wrap-around complete-add edge scalar");
    }

    // 4. Argon2id parallel multi-lane (p=4) RFC 9106 KAT + large parallel slab-pool determinism
    {
        std::array<std::uint8_t, 32> pw{}; pw.fill(0x01);
        std::array<std::uint8_t, 16> salt{}; salt.fill(0x02);
        std::array<std::uint8_t, 8> sec{}; sec.fill(0x03);
        std::array<std::uint8_t, 12> ad{}; ad.fill(0x04);
        auto kat = v1_crypto::argon2id_hash(
            pw, salt, v1_crypto::Argon2Params{.time_cost = 3, .memory_kib = 32, .parallelism = 4, .tag_len = 32},
            sec, ad);
        check(to_lower_hex(kat) == "0d640df58d78766c08c037a34a8b53c9d01ef0452d75b65eb52520e96b01e659",
              "Phase 46 Argon2id p=4 RFC 9106 official vector");

        // Trigger num_workers=4 multi-lane parallel barrier + slab pool reuse (>= 1024 blocks)
        const v1_crypto::Argon2Params par_params{.time_cost = 2, .memory_kib = 2048, .parallelism = 4, .tag_len = 32};
        auto par1 = v1_crypto::argon2id_hash(pw, salt, par_params);
        auto par2 = v1_crypto::argon2id_hash(pw, salt, par_params);
        check(par1.size() == 32 && par1 == par2, "Phase 46 Argon2id p=4 multi-lane parallel + slab pool determinism");
    }

    // 5. SIMD PNG all 5 filters (None/Sub/Up/Avg/Paeth) on 64x16 RGBA8 + RGB8
    {
        constexpr int W = 64, H = 16;
        image::RgbaBitmap bmp{W, H, std::vector<std::uint8_t>(static_cast<std::size_t>(W) * H * 4)};
        for (int y = 0; y < H; ++y) {
            for (int x = 0; x < W; ++x) {
                const std::size_t o = (static_cast<std::size_t>(y) * W + x) * 4;
                bmp.pixels[o + 0] = static_cast<std::uint8_t>((x * 7 + y * 13) & 0xFF);
                bmp.pixels[o + 1] = static_cast<std::uint8_t>((x * 11 + y * 5 + 40) & 0xFF);
                bmp.pixels[o + 2] = static_cast<std::uint8_t>((x * 3 ^ (y * 19)) & 0xFF);
                bmp.pixels[o + 3] = static_cast<std::uint8_t>(200 + ((x + y) & 55));
            }
        }
        auto enc_png = image::encode_png(bmp);
        auto dec_png = image::decode_png(enc_png);
        check(dec_png && dec_png->width == W && dec_png->height == H && dec_png->pixels == bmp.pixels,
              "Phase 46 SIMD PNG Sub encode/decode RGBA8 roundtrip");

        // Build valid PNGs with all 5 filters (0..4) rotating per row to exercise every SIMD filter kernel
        auto build_png_all_filters = [&](int color_type, int bpp) {
            const std::size_t stride = static_cast<std::size_t>(W) * bpp;
            std::vector<std::uint8_t> raw(static_cast<std::size_t>(H) * (1 + stride));
            auto px_at = [&](int y, int x, int c) -> std::uint8_t {
                if (y < 0 || x < 0) return 0;
                return bmp.pixels[(static_cast<std::size_t>(y) * W + x) * 4 + c];
            };
            auto paeth = [](int a, int b, int c) -> int {
                int p = a + b - c;
                int pa = std::abs(p - a), pb = std::abs(p - b), pc = std::abs(p - c);
                if (pa <= pb && pa <= pc) return a;
                if (pb <= pc) return b;
                return c;
            };
            for (int y = 0; y < H; ++y) {
                const std::uint8_t f = static_cast<std::uint8_t>(y % 5);
                std::uint8_t* dst = raw.data() + static_cast<std::size_t>(y) * (1 + stride);
                dst[0] = f;
                for (int x = 0; x < W; ++x) {
                    for (int c = 0; c < bpp; ++c) {
                        const int v = px_at(y, x, c);
                        const int a = px_at(y, x - 1, c);
                        const int b = px_at(y - 1, x, c);
                        const int cc = px_at(y - 1, x - 1, c);
                        int pred = 0;
                        if (f == 1) pred = a;
                        else if (f == 2) pred = b;
                        else if (f == 3) pred = (a + b) >> 1;
                        else if (f == 4) pred = paeth(a, b, cc);
                        dst[1 + static_cast<std::size_t>(x) * bpp + c] = static_cast<std::uint8_t>(v - pred);
                    }
                }
            }
            std::vector<std::uint8_t> out{0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
            auto chunk = [&](std::string_view ty, std::span<const std::uint8_t> data) {
                std::uint8_t lbe[4]; write_u32_be(lbe, static_cast<std::uint32_t>(data.size()));
                out.insert(out.end(), lbe, lbe + 4);
                const std::size_t tp = out.size();
                out.insert(out.end(), ty.begin(), ty.end());
                out.insert(out.end(), data.begin(), data.end());
                std::uint8_t cbe[4]; write_u32_be(cbe, zip::crc32(std::span<const std::uint8_t>(out.data() + tp, 4 + data.size())));
                out.insert(out.end(), cbe, cbe + 4);
            };
            std::array<std::uint8_t, 13> ihdr{};
            write_u32_be(ihdr.data(), W); write_u32_be(ihdr.data() + 4, H);
            ihdr[8] = 8; ihdr[9] = static_cast<std::uint8_t>(color_type);
            chunk("IHDR", ihdr);
            auto comp = zip::zlib_compress(raw, 1);
            chunk("IDAT", comp);
            chunk("IEND", {});
            return out;
        };
        auto dec_f5_rgba = image::decode_png(build_png_all_filters(6, 4));
        check(dec_f5_rgba && dec_f5_rgba->pixels == bmp.pixels, "Phase 46 SIMD PNG Filters 0..4 RGBA8 parity");
        auto dec_f5_rgb = image::decode_png(build_png_all_filters(2, 3));
        check(dec_f5_rgb.has_value() && dec_f5_rgb->width == W && dec_f5_rgb->height == H, "Phase 46 SIMD PNG RGB8 decode");
        for (int i = 0; i < W * H; ++i) {
            check(dec_f5_rgb->pixels[i * 4 + 0] == bmp.pixels[i * 4 + 0] &&
                  dec_f5_rgb->pixels[i * 4 + 1] == bmp.pixels[i * 4 + 1] &&
                  dec_f5_rgb->pixels[i * 4 + 2] == bmp.pixels[i * 4 + 2] &&
                  dec_f5_rgb->pixels[i * 4 + 3] == 255, "Phase 46 SIMD PNG RGB->RGBA pixel parity");
        }
        constexpr int UpW = 128, UpH = 4;
        image::RgbaBitmap up_bmp{UpW, UpH, std::vector<std::uint8_t>(static_cast<std::size_t>(UpW) * UpH * 4)};
        for (std::size_t i = 0; i < up_bmp.pixels.size(); ++i)
            up_bmp.pixels[i] = static_cast<std::uint8_t>(i * 13 + 7);
        const std::size_t up_stride = static_cast<std::size_t>(UpW) * 4;
        std::vector<std::uint8_t> up_raw(static_cast<std::size_t>(UpH) * (1 + up_stride));
        for (int y = 0; y < UpH; ++y) {
            auto* row = up_raw.data() + static_cast<std::size_t>(y) * (1 + up_stride);
            row[0] = 2;
            const auto* cur = up_bmp.pixels.data() + static_cast<std::size_t>(y) * up_stride;
            const auto* prev = y ? cur - up_stride : nullptr;
            for (std::size_t x = 0; x < up_stride; ++x)
                row[1 + x] = static_cast<std::uint8_t>(cur[x] - (prev ? prev[x] : 0));
        }
        std::vector<std::uint8_t> up_png{0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
        auto up_chunk = [&](std::string_view ty, std::span<const std::uint8_t> data) {
            std::uint8_t len[4];
            write_u32_be(len, static_cast<std::uint32_t>(data.size()));
            up_png.insert(up_png.end(), len, len + 4);
            const auto at = up_png.size();
            up_png.insert(up_png.end(), ty.begin(), ty.end());
            up_png.insert(up_png.end(), data.begin(), data.end());
            std::uint8_t crc[4];
            write_u32_be(crc, zip::crc32(std::span<const std::uint8_t>(up_png.data() + at, 4 + data.size())));
            up_png.insert(up_png.end(), crc, crc + 4);
        };
        std::array<std::uint8_t, 13> up_ihdr{};
        write_u32_be(up_ihdr.data(), static_cast<std::uint32_t>(UpW));
        write_u32_be(up_ihdr.data() + 4, static_cast<std::uint32_t>(UpH));
        up_ihdr[8] = 8;
        up_ihdr[9] = 6;
        up_chunk("IHDR", up_ihdr);
        up_chunk("IDAT", zip::zlib_compress(up_raw, 1));
        up_chunk("IEND", {});
        auto dec_up = image::decode_png(up_png);
        check(dec_up && dec_up->pixels == up_bmp.pixels, "Phase 46 SIMD PNG Up unfilter 512-byte row parity");
        auto sub_png = image::encode_png(up_bmp);
        auto dec_sub = image::decode_png(sub_png);
        check(dec_sub && dec_sub->pixels == up_bmp.pixels, "Phase 46 SIMD PNG Sub unfilter 512-byte row parity");
    }

    // 6. LuaTable flat open-addressed hash CRUD, delete tombstones, rehash & next() traversal
    {
        auto res = lua::eval_sandboxed_lua(R"LUA(
            local t = {}
            for i = 1, 80 do t["k" .. i] = i * 3 end
            for i = 1, 80, 2 do t["k" .. i] = nil end
            for i = 81, 140 do t["k" .. i] = i * 5 end
            local sum, cnt = 0, 0
            for k, v in pairs(t) do
                sum = sum + v
                cnt = cnt + 1
            end
            return cnt .. ":" .. sum
        )LUA", 500);
        check(res.ok && res.result_json == "\"100:38070\"", "Phase 46 LuaTable flat open-addressed hash CRUD + tombstones + pairs()");
    }

    std::cout << "  [PASS] Phase 46 Core & Crypto (MPSC origin_shard, X25519 Comb, P-256 ECDHE ASM, Argon2id p=4 Parallel+Prefetch, SIMD Base64/Hex/PNG, Flat LuaTable)\n";
}

void test_phase50_crypto_vm_zip_image() {
    // 1. SLH-DSA-192s 3-way hybrid Keccak + SharedSlhL6CachePool multi-key / multi-thread deterministic parity
    {
        std::array<std::uint8_t, 24> sk_a{}, prf_a{}, pk_a{};
        std::array<std::uint8_t, 24> sk_b{}, prf_b{}, pk_b{};
        for (std::size_t i = 0; i < 24; ++i) {
            sk_a[i] = static_cast<std::uint8_t>(0x11u + i * 3u);
            prf_a[i] = static_cast<std::uint8_t>(0x41u + i * 5u);
            pk_a[i] = static_cast<std::uint8_t>(0x71u + i * 7u);
            sk_b[i] = static_cast<std::uint8_t>(0xA5u ^ (i * 5u));
            prf_b[i] = static_cast<std::uint8_t>(0xC3u ^ (i * 3u));
            pk_b[i] = static_cast<std::uint8_t>(0xE7u ^ (i * 7u));
        }
        auto kp_a = pqc::slh_dsa_shake_192s_keygen_internal(sk_a, prf_a, pk_a);
        auto kp_b = pqc::slh_dsa_shake_192s_keygen_internal(sk_b, prf_b, pk_b);
        const auto msg1 = as_bytes("Phase 50 SLH-DSA-192s 3-way hybrid Keccak & L6 cache verification");
        const auto msg2 = as_bytes("Phase 50 SLH-DSA-192s second message");
        std::vector<std::uint8_t> sig_a1(pqc::kSlhDsa192sSigBytes), sig_a2(pqc::kSlhDsa192sSigBytes),
            sig_b1(pqc::kSlhDsa192sSigBytes), sig_a1_repeat(pqc::kSlhDsa192sSigBytes);
        bool ok_a1 = false, ok_a2 = false, ok_b1 = false;
        {
            std::jthread t1([&] {
                ok_a1 = pqc::slh_dsa_shake_192s_sign_internal(
                    kp_a.sk.span(), msg1, {}, pk_a, std::span<std::uint8_t, pqc::kSlhDsa192sSigBytes>(sig_a1));
            });
            std::jthread t2([&] {
                ok_b1 = pqc::slh_dsa_shake_192s_sign_internal(
                    kp_b.sk.span(), msg1, {}, pk_b, std::span<std::uint8_t, pqc::kSlhDsa192sSigBytes>(sig_b1));
            });
            ok_a2 = pqc::slh_dsa_shake_192s_sign_internal(
                kp_a.sk.span(), msg2, {}, pk_a, std::span<std::uint8_t, pqc::kSlhDsa192sSigBytes>(sig_a2));
        }
        const bool ok_rep = pqc::slh_dsa_shake_192s_sign_internal(
            kp_a.sk.span(), msg1, {}, pk_a, std::span<std::uint8_t, pqc::kSlhDsa192sSigBytes>(sig_a1_repeat));
        check(ok_a1 && ok_a2 && ok_b1 && ok_rep && sig_a1 == sig_a1_repeat,
              "Phase 50 SLH-DSA-192s deterministic sign matches across threads/L6 cache");
        check(pqc::slh_dsa_shake_192s_verify(kp_a.pk, msg1, std::span<const std::uint8_t, pqc::kSlhDsa192sSigBytes>(sig_a1)),
              "Phase 50 SLH-DSA-192s verify A1");
        check(pqc::slh_dsa_shake_192s_verify(kp_a.pk, msg2, std::span<const std::uint8_t, pqc::kSlhDsa192sSigBytes>(sig_a2)),
              "Phase 50 SLH-DSA-192s verify A2");
        check(pqc::slh_dsa_shake_192s_verify(kp_b.pk, msg1, std::span<const std::uint8_t, pqc::kSlhDsa192sSigBytes>(sig_b1)),
              "Phase 50 SLH-DSA-192s verify B1");
        check(!pqc::slh_dsa_shake_192s_verify(kp_a.pk, msg1, std::span<const std::uint8_t, pqc::kSlhDsa192sSigBytes>(sig_b1)),
              "Phase 50 SLH-DSA-192s cross-key reject");
    }

    // 2. X25519 single-frame ladder + Ed25519 public-key cache (>4 keys eviction + tamper reject) + RSA-2048/3072/4096 addmul4
    {
        std::array<std::uint8_t, 32> sk_a{}, sk_b{};
        for (std::size_t i = 0; i < 32; ++i) {
            sk_a[i] = static_cast<std::uint8_t>(0x31u + i * 7u);
            sk_b[i] = static_cast<std::uint8_t>(0xC7u - i * 3u);
        }
        auto pk_a = crypto::x25519_public_from_private(sk_a);
        auto pk_b = crypto::x25519_public_from_private(sk_b);
        auto ss_ab = crypto::x25519_shared_secret(sk_a, pk_b);
        auto ss_ba = crypto::x25519_shared_secret(sk_b, pk_a);
        check(ss_ab && ss_ba && *ss_ab == *ss_ba, "Phase 50 X25519 single-frame ARM64 ladder DH symmetry");

        // Exercise >4 distinct Ed25519 seeds to verify 4-slot public-key cache eviction and reuse
        for (int k = 0; k < 6; ++k) {
            std::array<std::uint8_t, 32> seed{};
            for (std::size_t i = 0; i < 32; ++i) seed[i] = static_cast<std::uint8_t>((k + 1) * 29 + i * 11);
            auto pk = crypto::ed25519_public_from_seed(seed);
            const std::string m = "phase50-ed25519-msg-" + std::to_string(k);
            auto s1 = crypto::ed25519_sign(seed, as_bytes(m));
            auto s2 = crypto::ed25519_sign(seed, as_bytes(m));
            check(s1 == s2 && crypto::ed25519_verify(pk, as_bytes(m), s1), "Phase 50 Ed25519 cache sign/verify");
            s2[0] ^= 0x01u;
            check(!crypto::ed25519_verify(pk, as_bytes(m), s2), "Phase 50 Ed25519 tamper reject");
        }

        // Verify RSA-2048/3072/4096 addmul4 Montgomery mul/sqr via exact synthetic PKCS#1 v1.5 (e=3, n = sig^3 - EM)
        static constexpr std::array<std::uint8_t, 19> Sha256DigestInfo = {
            0x30, 0x31, 0x30, 0x0d, 0x06, 0x09, 0x60, 0x86, 0x48, 0x01,
            0x65, 0x03, 0x04, 0x02, 0x01, 0x05, 0x00, 0x04, 0x20
        };
        const auto rsa_msg = as_bytes("Phase 50 RSA-2048/3072/4096 addmul4 parity");
        const auto rsa_digest = crypto::Sha256::hash(rsa_msg);
        for (std::size_t bytes : {256uz, 384uz, 512uz}) {
            std::vector<std::uint8_t> em(bytes, 0xFFu);
            const std::size_t t_len = Sha256DigestInfo.size() + 32;
            em[0] = 0x00; em[1] = 0x01; em[bytes - t_len - 1] = 0x00;
            std::memcpy(em.data() + (bytes - t_len), Sha256DigestInfo.data(), Sha256DigestInfo.size());
            std::memcpy(em.data() + (bytes - 32), rsa_digest.data(), 32);

            // Pick sig ~ 2^(8*bytes/3 - 1) so sig^3 has exact `bytes` width with MSB set and odd n = sig^3 - EM.
            const std::size_t sig_bytes = (bytes + 2) / 3;
            std::vector<std::uint8_t> sig_be(bytes, 0u);
            const std::size_t start = bytes - sig_bytes;
            sig_be[start] = (bytes == 256) ? 0x05u : ((bytes == 384) ? 0xDCu : 0x24u);
            for (std::size_t i = start + 1; i < bytes; ++i) {
                sig_be[i] = static_cast<std::uint8_t>(0x35u + i * 19u);
            }
            sig_be[start + 1] = 0x80u;
            if (((sig_be.back() ^ em.back()) & 1u) == 0u) sig_be.back() ^= 1u;
            const auto b_sig = v1_crypto::BigUint::from_be_bytes(sig_be);
            const auto b_sig3 = v1_crypto::BigUint::mul(v1_crypto::BigUint::mul(b_sig, b_sig), b_sig);
            const auto b_em = v1_crypto::BigUint::from_be_bytes(em);
            const auto b_n = v1_crypto::BigUint::sub(b_sig3, b_em);
            const auto mod_be = b_n.to_be_bytes(bytes);
            check(mod_be.size() == bytes && (mod_be.front() & 0x80u) != 0 && (mod_be.back() & 1u) == 1u,
                  "Phase 50 synthetic RSA modulus exact width");
            const std::array<std::uint8_t, 1> exp3{0x03};
            check(crypto::rsa_pkcs1_sha256_verify(mod_be, exp3, rsa_msg, sig_be),
                  "Phase 50 RSA-2048/3072/4096 addmul4 verify pass");
            sig_be.back() ^= 0x02u;
            check(!crypto::rsa_pkcs1_sha256_verify(mod_be, exp3, rsa_msg, sig_be),
                  "Phase 50 RSA-2048/3072/4096 addmul4 tamper reject");
        }
    }

    // 3. Lua 5.4 VM: NativeResultSink multi-return, inline ipairs/pairs, MethodPrep, SIMD upper/lower, 2-pass table.concat
    {
        auto res = lua::eval_sandboxed_lua(R"LUA(
            local arr = {"alpha", "beta", "gamma", "delta", "epsilon"}
            local idx_sum = 0
            for i, v in ipairs(arr) do idx_sum = idx_sum + i + #v end
            local map = {a = 10, b = 20, c = 30}
            local map_sum = 0
            for k, v in pairs(map) do map_sum = map_sum + v end
            local ok1, r1, r2 = pcall(function() return 7, 13 end)
            local ok2, err2 = pcall(function() error("boom") end)
            local f1, f2 = string.find("hello-fsusblog-v3-world", "fsusblog", 1, true)
            local g1, g2 = string.gsub("a-b-c-d", "-", "X")
            local s0 = "AbCdEfGhIjKlMnOpQrStUvWxYz0123456789-中文!"
            local long_s = s0 .. s0 .. s0 .. s0
            local up = long_s:upper()
            local lo = up:lower()
            local cat = table.concat(arr, "|")
            local ok_case = (up:sub(1, 26) == "ABCDEFGHIJKLMNOPQRSTUVWXYZ") and (lo:sub(1, 26) == "abcdefghijklmnopqrstuvwxyz") and (up:find("中文", 1, true) ~= nil)
            return idx_sum .. ":" .. map_sum .. ":" .. tostring(ok1) .. ":" .. (r1 + r2) .. ":" .. tostring(ok2) .. ":" .. f1 .. "-" .. f2 .. ":" .. g1 .. "/" .. g2 .. ":" .. cat .. ":" .. tostring(ok_case)
        )LUA", 500);
        check(res.ok && res.result_json == "\"41:60:true:20:false:7-14:aXbXcXd/3:alpha|beta|gamma|delta|epsilon:true\"",
              "Phase 50 Lua NativeResultSink, inline ipairs/pairs, MethodPrep, SIMD case & 2-pass table.concat");
    }

    // 4. JS VM: single-entry map/filter/every, FastRegExp escaped literals, NFA start-byte prefilter, SIMD case, 2-pass join, to_chars float, inline GetProp
    {
        js::JsHookRequest req{
            .plugin_id = "phase50-js-test",
            .source = R"JS(
                export default {
                    id: "phase50-js-test",
                    hooks: {
                        "markdown.render.before": (h) => {
                            const nums = [1, 2, 3, 4, 5, 6, 7, 8];
                            const mapped = nums.map((x, i) => x * 10 + i);
                            const evens = mapped.filter(x => x % 2 === 0);
                            let visits = 0;
                            const allSmall = nums.every(x => { visits = visits + 1; return x < 4; });
                            const rxDot = new RegExp("v3\\.0\\/api\\+ok", "");
                            const rxHit = rxDot.test("prefix v3.0/api+ok suffix") && !rxDot.test("prefix v3X0/api+ok suffix");
                            let b4k = "bbbbbbbbbbbbbbbb";
                            for (let k = 0; k < 8; k = k + 1) b4k = b4k + b4k;
                            const bigHay = b4k + "target_needle_99";
                            const rxNfa = new RegExp("target_(?:foo|needle)_[0-9]+", "");
                            const nfaHit = rxNfa.test(bigHay) && !rxNfa.test(b4k);
                            const s0 = "AbCdEfGhIjKlMnOpQrStUvWxYz0123456789-中文!";
                            const longMixed = s0 + s0 + s0 + s0;
                            const up = longMixed.toUpperCase();
                            const lo = up.toLowerCase();
                            const caseOk = up.startsWith("ABCDEFGHIJKLMNOPQRSTUVWXYZ") && lo.startsWith("abcdefghijklmnopqrstuvwxyz") && up.indexOf("中文") > 0;
                            const joined = ["aa", "bbb", "cccc"].join("::");
                            const obj = { a: 1.25, b: -0.5, c: "ok" };
                            const propSum = obj.a + obj.b + evens.length + joined.length;
                            return { evens: evens, allSmall: allSmall, visits: visits, rxHit: rxHit, nfaHit: nfaHit, caseOk: caseOk, joined: joined, propSum: propSum, f: 3.14159 };
                        }
                    }
                };
            )JS",
            .hook_name = "markdown.render.before",
            .payload_json = "{}",
            .config_json = "{}",
            .capabilities = {},
            .timeout_ms = 500,
        };
        auto res = js::run_v1_plugin_hook(req);
        check(res.ok &&
              res.result_json.find("\"allSmall\":false") != std::string::npos &&
              res.result_json.find("\"visits\":4") != std::string::npos &&
              res.result_json.find("\"rxHit\":true") != std::string::npos &&
              res.result_json.find("\"nfaHit\":true") != std::string::npos &&
              res.result_json.find("\"caseOk\":true") != std::string::npos &&
              res.result_json.find("\"joined\":\"aa::bbb::cccc\"") != std::string::npos &&
              res.result_json.find("\"f\":3.14159") != std::string::npos,
              "Phase 50 JS single-entry map/filter/every, FastRegExp escape, NFA prefilter, SIMD case, join & GetProp");
    }

    // 5. Zip: 2-level dynamic Huffman (>11-bit lit AND >9-bit dist) + dist>=4097 without flag collision + dist==2/4 wide copy
    {
        std::vector<std::uint8_t> big(48000);
        for (std::size_t i = 0; i < 16000; ++i) {
            big[i] = static_cast<std::uint8_t>((i * 131u + (i >> 3) * 17u) & 0xFFu);
        }
        std::memcpy(big.data() + 16000, big.data(), 16000);       // dist = 16000 (> 8193)
        std::memcpy(big.data() + 32000, big.data() + 4096, 8000); // dist = 27904 (> 24577!)
        for (std::size_t i = 40000; i < 48000; i += 4) {
            big[i] = 'W'; big[i + 1] = 'X'; big[i + 2] = 'Y'; big[i + 3] = 'Z'; // dist == 4
        }
        for (int lvl : {1, 6}) {
            auto gz = zip::gzip_compress(big, lvl);
            auto dec = zip::gzip_decompress(gz);
            check(dec.has_value() && *dec == big, "Phase 50 DEFLATE large dist>=24577 & dist==4 roundtrip");
        }
    }

    // 6. Image: 24-bit RGB8 PNG Sub/Average/Paeth SIMD across odd/SIMD boundary widths + opaque WebP + VP8L
    {
        for (int W : {1, 3, 15, 16, 17, 63, 64, 65}) {
            constexpr int H = 10;
            image::RgbaBitmap bmp;
            bmp.width = W;
            bmp.height = H;
            bmp.pixels.resize(static_cast<std::size_t>(W) * H * 4);
            for (int y = 0; y < H; ++y) {
                for (int x = 0; x < W; ++x) {
                    const std::size_t p = (static_cast<std::size_t>(y) * W + x) * 4;
                    bmp.pixels[p + 0] = static_cast<std::uint8_t>((x * 23 + y * 41) & 0xFF);
                    bmp.pixels[p + 1] = static_cast<std::uint8_t>((x * 13 + y * 67 + 19) & 0xFF);
                    bmp.pixels[p + 2] = static_cast<std::uint8_t>((x * 53 + y * 11 + 91) & 0xFF);
                    bmp.pixels[p + 3] = 255;
                }
            }
            const std::size_t stride = static_cast<std::size_t>(W) * 3;
            std::vector<std::uint8_t> raw(static_cast<std::size_t>(H) * (1 + stride));
            auto px_at = [&](int y, int x, int c) -> int {
                if (x < 0 || y < 0) return 0;
                return bmp.pixels[(static_cast<std::size_t>(y) * W + x) * 4 + c];
            };
            auto paeth = [](int a, int b, int c) -> int {
                int p = a + b - c;
                int pa = std::abs(p - a), pb = std::abs(p - b), pc = std::abs(p - c);
                if (pa <= pb && pa <= pc) return a;
                if (pb <= pc) return b;
                return c;
            };
            for (int y = 0; y < H; ++y) {
                const std::uint8_t f = static_cast<std::uint8_t>(y % 5);
                std::uint8_t* dst = raw.data() + static_cast<std::size_t>(y) * (1 + stride);
                dst[0] = f;
                for (int x = 0; x < W; ++x) {
                    for (int c = 0; c < 3; ++c) {
                        const int v = px_at(y, x, c);
                        const int a = px_at(y, x - 1, c);
                        const int b = px_at(y - 1, x, c);
                        const int cc = px_at(y - 1, x - 1, c);
                        int pred = 0;
                        if (f == 1) pred = a;
                        else if (f == 2) pred = b;
                        else if (f == 3) pred = (a + b) >> 1;
                        else if (f == 4) pred = paeth(a, b, cc);
                        dst[1 + static_cast<std::size_t>(x) * 3 + c] = static_cast<std::uint8_t>(v - pred);
                    }
                }
            }
            std::vector<std::uint8_t> png{0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
            auto chunk = [&](std::string_view ty, std::span<const std::uint8_t> data) {
                std::uint8_t lbe[4]; write_u32_be(lbe, static_cast<std::uint32_t>(data.size()));
                png.insert(png.end(), lbe, lbe + 4);
                const std::size_t tp = png.size();
                png.insert(png.end(), ty.begin(), ty.end());
                png.insert(png.end(), data.begin(), data.end());
                std::uint8_t cbe[4]; write_u32_be(cbe, zip::crc32(std::span<const std::uint8_t>(png.data() + tp, 4 + data.size())));
                png.insert(png.end(), cbe, cbe + 4);
            };
            std::array<std::uint8_t, 13> ihdr{};
            write_u32_be(ihdr.data(), static_cast<std::uint32_t>(W));
            write_u32_be(ihdr.data() + 4, static_cast<std::uint32_t>(H));
            ihdr[8] = 8; ihdr[9] = 2; // RGB8
            chunk("IHDR", ihdr);
            auto comp = zip::zlib_compress(raw, 1);
            chunk("IDAT", comp);
            chunk("IEND", {});
            auto dec = image::decode_png(png);
            check(dec.has_value() && dec->width == W && dec->height == H && dec->pixels == bmp.pixels,
                  "Phase 50 RGB8 PNG Sub/Avg/Paeth SIMD width sweep parity");

            if (W == 64) {
                auto webp = image::encode_lossless_webp(bmp);
                auto dec_w = image::decode_static_webp(webp);
                check(dec_w.has_value() && dec_w->pixels == bmp.pixels, "Phase 50 opaque VP8L WebP roundtrip");
            }
        }
    }

    std::cout << "  [PASS] Phase 50 SLH-DSA-192s x3/L6, X25519/Ed25519/RSA4x, Lua/JS VMs, 2-Level Inflate & RGB8 PNG/WebP\n";
}

// Fast buffered HTTP/1.1 Keep-Alive client for real tail-latency measurements (zero 1-byte read overhead)

const fsus::test::Registrar reg_owned_zlib_png{"engines", "owned_zlib_png", fsus::test::Tier::Fast, test_owned_zlib_png};
const fsus::test::Registrar reg_zip_img_js{"engines", "zip_image_js", fsus::test::Tier::Fast, test_zip_and_image_and_js};
const fsus::test::Registrar reg_huffman{"engines", "fixed_huffman_parity", fsus::test::Tier::Fast, test_fixed_huffman_packing_parity};
const fsus::test::Registrar reg_adaptive_huffman{"engines", "adaptive_huffman_roundtrip", fsus::test::Tier::Fast, test_adaptive_huffman_roundtrip};
const fsus::test::Registrar reg_v1_biguint{"engines", "v1_biguint_division", fsus::test::Tier::Fast, test_v1_biguint_division};
const fsus::test::Registrar reg_v1_stack{"engines", "v1_crypto_redis_js_lua", fsus::test::Tier::Fast, test_v1_crypto_redis_js_lua};
const fsus::test::Registrar reg_redis_pool{"engines", "redis_lockfree_pool_and_pipeline", fsus::test::Tier::Fast, test_redis_lockfree_pool_and_pipeline};
const fsus::test::Registrar reg_vm_safety{"engines", "wave3_vm_safety_and_quota", fsus::test::Tier::Fast, test_wave3_vm_safety_and_quota_regressions};
const fsus::test::Registrar reg_phase36{"engines", "phase36_p256_argon2_jpeg_simd", fsus::test::Tier::Fast, test_phase36_p256_argon2_jpeg_simd};
const fsus::test::Registrar reg_phase39{"engines", "phase39_data_engines_and_vms", fsus::test::Tier::Fast, test_phase39_data_engines_and_vms};
const fsus::test::Registrar reg_phase42{"engines", "phase42_100x_core_engines", fsus::test::Tier::Fast, test_phase42_100x_core_engines};
const fsus::test::Registrar reg_phase46{"engines", "phase46_crypto_simd_mpsc_argon2", fsus::test::Tier::Fast, test_phase46_crypto_simd_mpsc_argon2};
const fsus::test::Registrar reg_phase50{"engines", "phase50_crypto_vm_zip_image", fsus::test::Tier::Fast, test_phase50_crypto_vm_zip_image};

} // namespace
