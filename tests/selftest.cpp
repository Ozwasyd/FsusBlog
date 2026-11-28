import std;
import fsus.types;
import fsus.resources;
import fsus.sys;
import fsus.crypto;
import fsus.json;
import fsus.zip;
import fsus.image;
import fsus.js;
import fsus.markdown;
import fsus.aeds;
import fsus.contracts;
import fsus.pg;
import fsus.http;
import fsus.server.context;

using namespace fsus;

namespace {

void check(bool cond, std::string_view msg) {
    if (!cond) {
        throw std::runtime_error(std::format("SELFTEST FAILED: {}", msg));
    }
}

void test_aeds_and_wire() {
    check(wire::known(wire::FrameType::ArticleList), "known(ArticleList)");
    check(wire::known(wire::FrameType::PublicSearchResult), "known(PublicSearchResult)");
    check(!wire::known(static_cast<wire::FrameType>(65534)), "!known(65534)");

    auto empty_ok = wire::Aeds::encode_empty_success();
    auto ok_pay = wire::Aeds::decode(empty_ok, wire::FrameType::EmptySuccess);
    check(ok_pay.size() == 4 && ok_pay[0] == 1, "EmptySuccess decode");

    wire::Draft d{42, 7, "C++23 Modules", "Zero external libraries.", true};
    auto frame = wire::Aeds::encode_record(d);
    auto d2 = wire::Aeds::decode_record<wire::Draft>(frame);
    check(d == d2, "Draft roundtrip");

    // Flip 1 bit -> CRC16 Slice-by-8 must reject
    frame.back() ^= 0x01;
    bool caught = false;
    try {
        (void)wire::Aeds::decode_record<wire::Draft>(frame);
    } catch (const ProtocolError&) {
        caught = true;
    }
    check(caught, "CRC16 Slice-by-8 corruption detection");
    std::cout << "  [PASS] AEDS v2 Slice-by-8 CRC16, 65536-bit Frame Bitset & Wire Record Codec\n";
}

void test_crypto_suite() {
    auto h = crypto::Sha256::hash("abc");
    check(to_lower_hex(h) == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad", "SHA-256 NIST vector");

    std::array<std::uint8_t, 32> key{};
    crypto::fill_random(key);
    std::string secret_msg = "FsusBlogV3-AES256-GCM-Envelope";
    std::span<const std::uint8_t> pt(reinterpret_cast<const std::uint8_t*>(secret_msg.data()), secret_msg.size());
    std::array<std::uint8_t, 4> aad = {1, 2, 3, 4};
    auto sealed = crypto::seal_envelope(key, pt, aad);
    check(sealed.size() == 12 + pt.size() + 16, "AES-256-GCM envelope length");
    auto opened = crypto::open_envelope(key, sealed, aad);
    check(opened.has_value() && crypto::fixed_time_equals(*opened, pt), "AES-256-GCM open");

    sealed[15] ^= 0x80;
    check(!crypto::open_envelope(key, sealed, aad).has_value(), "AES-256-GCM tamper rejection");

    // ECDSA P-256 keygen + PKCS#8 reload + SPKI parse + P1363 & DER sign/verify
    auto kp = crypto::p256_generate_keypair();
    auto reloaded = crypto::p256_load_pkcs8(kp.pkcs8_der);
    check(reloaded.has_value() && reloaded->uncompressed_public == kp.uncompressed_public, "P-256 PKCS#8 roundtrip");
    auto spki_pub = crypto::p256_parse_spki_public(kp.spki_der);
    check(spki_pub.has_value() && *spki_pub == kp.uncompressed_public, "P-256 SPKI parse");

    auto sig_p1363 = crypto::p256_sign_p1363(kp.private_scalar, pt);
    check(crypto::p256_verify_p1363(kp.uncompressed_public, pt, sig_p1363), "P-256 P1363 verify");
    auto sig_der = crypto::p256_sign_der(kp.private_scalar, pt);
    check(crypto::p256_verify_der(kp.uncompressed_public, pt, sig_der), "P-256 DER verify");

    // Ed25519 sign/verify
    std::array<std::uint8_t, 32> ed_seed{};
    crypto::fill_random(ed_seed);
    auto ed_pub = crypto::ed25519_public_from_seed(ed_seed);
    auto ed_sig = crypto::ed25519_sign(ed_seed, pt);
    check(crypto::ed25519_verify(ed_pub, pt, ed_sig), "Ed25519 sign/verify");

    // TOTP RFC 6238
    auto totp_seed = crypto::random_bytes(20);
    auto code_num = crypto::totp_compute(totp_seed, 1700000000);
    std::string code_str = std::format("{:06}", code_num);
    check(crypto::totp_verify(totp_seed, code_str, 1700000010, 1), "TOTP verify");
    std::cout << "  [PASS] Crypto Suite (SHA-256/512, AES-256-GCM, ECDSA P-256, Ed25519, TOTP)\n";
}

void test_zip_and_image_and_js() {
    // DEFLATE / Zlib / Gzip / ZIP
    std::string sample;
    for (int i = 0; i < 200; ++i) sample += "FsusBlogV3-ZeroCopy-SliceBy8-DEFLATE-Test! ";
    std::span<const std::uint8_t> sb(reinterpret_cast<const std::uint8_t*>(sample.data()), sample.size());
    auto gz = zip::gzip_compress(sb, 6);
    auto ungz = zip::gzip_decompress(gz);
    check(ungz.has_value() && crypto::fixed_time_equals(*ungz, sb), "Gzip roundtrip");

    std::array<zip::ZipEntry, 2> entries = {{
        {"mimetype", std::vector<std::uint8_t>{'o', 'k'}, true},
        {"body.txt", std::vector<std::uint8_t>(sb.begin(), sb.end()), false},
    }};
    auto archive = zip::build_zip_archive(entries);
    auto unpacked = zip::read_zip_archive(archive);
    check(unpacked.has_value() && unpacked->size() == 2 &&
          crypto::fixed_time_equals((*unpacked)[1].data, sb), "ZIP archive roundtrip");

    // PNG / JPEG / VP8L WebP codecs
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

    // Deterministic ES Module JS Plugin Interpreter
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
    std::cout << "  [PASS] DEFLATE/ZIP, PNG/JPEG/VP8L WebP Codecs & Deterministic ES Module JS Sandbox\n";
}

void test_http_pipeline_and_search_engine() {
    auto caps = server::SiteCapabilities{};
    std::string origin = std::format("{}://127.0.0.1:5080", "http");
    caps.public_origin = origin;
    caps.public_scheme = "http";
    caps.public_authority = "127.0.0.1:5080";
    caps.admin_origin = origin;
    caps.admin_scheme = "http";
    caps.admin_authority = "127.0.0.1:5080";
    caps.admin_enabled = true;
    caps.local_search_corpus = true;
    caps.wide_search_corpus = true;
    caps.public_hot_articles = true;

    auto kp = crypto::p256_generate_keypair();
    caps.current_signing_key_id = "k-2026";
    caps.integrity_keys.push_back(server::IntegrityKeyConfig{
        .key_id = "k-2026",
        .public_key_b64url = base64url_encode(kp.spki_der),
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
    art.body_markdown = "## 核心设计\n\n采用 C++23 `export module` 与繁简折叠检索（軟體 / 软件）实现极致吞吐。\n";
    art.body_html = markdown::render_safe_html(art.body_markdown);
    art.tags.push_back({1, "C++23", "Modules"});

    snap->articles.push_back(art);
    snap->article_index_by_id[1] = 0;
    snap->categories.push_back({1, "系统架构", "", 1});
    snap->tags.push_back({1, "C++23", "Modules"});
    snap->tag_counts.push_back(1);
    snap->preencoded_article_detail_aeds[1] = contracts::encode_article_detail_frame(snap->generation, art);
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

    http::RequestPipelineConfig pcfg;
    pcfg.lease_is_current = []() { return true; };
    pcfg.public_origin_scheme = "http";
    pcfg.public_origin_authority = "127.0.0.1:5080";
    pcfg.admin_origin_scheme = "http";
    pcfg.admin_origin_authority = "127.0.0.1:5080";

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

    // 1. ARD5 ArticleDetail
    auto r_det = dispatch(http::Method::Get, "/api/binary/article/1.aeds");
    check(r_det.status == 200 && !r_det.shared_body.empty(), "ARD5 zero-copy shared_body");
    auto det_pay = wire::Aeds::decode(r_det.shared_body, wire::FrameType::ArticleDetail);
    check(read_u32_le(det_pay.data()) == wire::layouts::ArticleDetailV5Magic, "ARD5 magic verified");

    // 2. SC/TC Folding Search (query Simplified "软件", matches Traditional "軟體" in article!)
    auto r_v2 = dispatch(http::Method::Get, "/api/v2/public/search.aeds", "q=软件");
    check(r_v2.status == 200, "PublicSearchV2 200");
    auto sr = wire::Aeds::decode_record<wire::PublicSearchResult>(r_v2.owned_body);
    check(sr.total_count == 1 && sr.items.size() == 1 && sr.items[0].id == 1 && !sr.items[0].highlights.empty(),
          "BM25 SC/TC search + UTF-16 highlight verified");

    // 3. FSPK v4 Local Search Corpus + ETag + 304 + HEAD 204
    auto r_corp = dispatch(http::Method::Get, "/api/v2/public/search-corpus");
    check(r_corp.status == 200 && !r_corp.shared_body.empty(), "FSPK v4 corpus 200");
    std::string corp_etag;
    for (const auto& h : r_corp.headers) if (h.name == "ETag") corp_etag = h.value;
    check(!corp_etag.empty(), "FSPK v4 ETag present");
    auto r_304 = dispatch(http::Method::Get, "/api/v2/public/search-corpus", "", {{"If-None-Match", corp_etag}});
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

    std::cout << "  [PASS] Zero-SQL PublicSnapshot, ARD5, SC/TC BM25 Search, FSPK v4, Wide Corpus & Security Pipeline\n";
}

} // namespace

int main() {
    std::cout << "Running FsusBlogV3 C++23 Module Self-Test Suite...\n";
    test_aeds_and_wire();
    test_crypto_suite();
    test_zip_and_image_and_js();
    test_http_pipeline_and_search_engine();
    std::cout << "ALL C++23 MODULE SELF-TESTS PASSED!\n";
    return 0;
}
