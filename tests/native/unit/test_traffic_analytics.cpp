import std;
import fsus.types;
import fsus.crypto;
import fsus.server.context;
import fsus.test;

using namespace fsus;
using fsus::test::check;
using fsus::test::require;

namespace {

void test_hll4096_accuracy_and_merge() {
    HyperLogLog4096 empty;
    check(empty.empty(), "Fresh HLL is empty");
    check(empty.estimate() == 0, "Empty HLL estimates 0");

    auto hash_key = [](std::string_view k) -> std::uint64_t {
        auto d = crypto::Sha256::hash(k);
        return read_u64_le(d.data());
    };

    // Small range exactness (LinearCounting)
    HyperLogLog4096 small;
    for (int i = 0; i < 10; ++i) {
        small.add_hash(hash_key(std::format("visitor-{}", i)));
    }
    const auto small_est = small.estimate();
    check(small_est >= 9 && small_est <= 11, "Small-range HLL estimates ~10 visitors accurately");

    // Duplicate insertion idempotency
    for (int i = 0; i < 10; ++i) {
        small.add_hash(hash_key(std::format("visitor-{}", i)));
    }
    check(small.estimate() == small_est, "Duplicate visitor hashes do not inflate HLL estimate");

    // Medium range + lossless multi-instance union merge
    HyperLogLog4096 a, b, direct_union;
    for (int i = 0; i < 1500; ++i) {
        const std::uint64_t h = hash_key(std::format("user-{}", i));
        a.add_hash(h);
        direct_union.add_hash(h);
    }
    for (int i = 500; i < 2500; ++i) {
        const std::uint64_t h = hash_key(std::format("user-{}", i));
        b.add_hash(h);
        direct_union.add_hash(h);
    }
    HyperLogLog4096 merged = a;
    merged.merge(b);
    check(merged.regs == direct_union.regs, "Merged HLL registers equal direct union bit-for-bit");
    const auto union_est = merged.estimate();
    check(union_est >= 2300 && union_est <= 2700, "2500-visitor HLL union within expected error bounds");
}

void test_ipv6_cidr_and_region_matcher() {
    for (auto invalid : {"", "1.2.3.4:80", "010.0.0.1", "10.1.2.256", "192.0.2.1/033",
                         "[2001:db8::2]", "fe80::1%eth0", "::ffff:192.0.02.1", "1:::",
                         "::ffff:c000:201/95", "2001:db8::/129", "192.0.2.1/33", "::/-0",
                         "::/+1", "2001:db8::/64/7", "::1/01", "2001:db8::/","::1,::2"}) {
        check(!PolicyPrefix::parse(invalid), "Reject invalid or ambiguous policy input");
    }
    check(PolicyPrefix::parse("::FFFF:c000:201/120")->text() == "192.0.2.0/24" &&
          PolicyPrefix::parse("::ffff:192.0.2.1")->text() == "192.0.2.1" &&
          PolicyPrefix::parse("192.0.2.1/32")->text() == "192.0.2.1",
          "Mapped CIDRs and full-length hosts use canonical IPv4 keys");
    check(PolicyPrefix::parse("2001:0DB8:0000:0:1:0:0:1/128")->text() == "2001:db8::1:0:0:1" &&
          PolicyPrefix::parse("2001:db8:1:2:ffff::1/65")->text() == "2001:db8:1:2:8000::/65" &&
          PolicyPrefix::parse("::1/0")->text() == "::/0" &&
          PolicyPrefix::parse("::192.0.2.1")->text() == "::c000:201",
          "Canonical IPv6 compression, masking and unmapped IPv4 tails");
    IpPolicyTable policies;
    policies.add(PolicyPrefix::parse("::/0").value(), 10);
    policies.add(PolicyPrefix::parse("2001:db8::/64").value(), 20);
    policies.add(PolicyPrefix::parse("2001:db8::1").value(), 30);
    policies.add(PolicyPrefix::parse("2001:db8::1").value(), 15);
    policies.add(PolicyPrefix::parse("ffff:ffff:ffff:ffff:ffff:ffff:ffff:ffff").value());
    policies.add(PolicyPrefix::parse("192.0.2.0/24").value(), 20);
    policies.add(PolicyPrefix::parse("192.0.2.4").value(), 25);
    policies.add(PolicyPrefix::parse("198.51.100.0/24").value());
    policies.finalize();
    auto matches = [&](std::string_view ip, std::int64_t now) {
        return policies.contains(PolicyAddress::parse(ip).value(), now);
    };
    check(matches("::", 9) && !matches("::", 10) && !matches("203.0.113.1", 9) &&
          matches("2001:db8::ffff:ffff:ffff:ffff", 19) && !matches("2001:db8:0:1::", 19) &&
          matches("2001:db8::1", 29) && !matches("2001:db8::1", 30) &&
          matches("ffff:ffff:ffff:ffff:ffff:ffff:ffff:ffff", 31),
          "IPv6 prefix bounds and latest overlapping expiry without rebuilding");
    check(matches("::ffff:192.0.2.4", 24) && !matches("192.0.2.4", 25) &&
          !matches("192.0.2.5", 20) && matches("::ffff:c633:6401", 30),
          "IPv4 and mapped addresses share permanent and timed rules");

    auto v6_loop = IpCidrTable::parse_ipv6("::1");
    require(v6_loop.has_value(), "Parse ::1");
    check(v6_loop->hi == 0 && v6_loop->lo == 1, "::1 binary representation");

    auto v6_mapped = IpCidrTable::parse_ipv6("::ffff:192.0.2.42");
    require(v6_mapped.has_value(), "Parse IPv4-mapped IPv6");
    auto extracted = IpCidrTable::extract_ipv4_mapped_v6(*v6_mapped);
    require(extracted.has_value(), "Extract mapped IPv4");
    check(*extracted == IpCidrTable::parse_ipv4("192.0.2.42").value(), "Mapped IPv4 value exact");

    check(!IpCidrTable::parse_ipv6("2001:db8:::1").has_value(), "Reject triple colon");
    check(!IpCidrTable::parse_ipv6("2001:db8::1::2").has_value(), "Reject double ::");
    check(!IpCidrTable::parse_ipv6(":1").has_value(), "Reject leading single colon");

    server::SiteTrafficAggregator agg;
    server::TrafficRegionMatcher matcher;
    std::istringstream csv(
        "# Mixed IPv4 + IPv6 longest-prefix test\n"
        "192.0.2.0/24,CN-SH\n"
        "192.0.2.128/25,CN-BJ\n"
        "2001:db8::/32,US\n"
        "2001:db8:abcd::/48,JP\n"
        "invalid-cidr,ZZ\n"
        "2001:db8:1::/48,bad_region_code\n");
    require(matcher.load_from_stream(csv, agg), "Load mixed IPv4/IPv6 CSV");

    check(agg.region_name(matcher.lookup("192.0.2.10")) == "CN-SH", "IPv4 /24 match");
    check(agg.region_name(matcher.lookup("192.0.2.200")) == "CN-BJ", "IPv4 longest-prefix /25 overrides /24");
    check(agg.region_name(matcher.lookup("::ffff:192.0.2.10")) == "CN-SH", "IPv4-mapped IPv6 falls back to IPv4 table");
    check(agg.region_name(matcher.lookup("2001:db8::1")) == "US", "IPv6 /32 match");
    check(agg.region_name(matcher.lookup("2001:db8:abcd::cafe")) == "JP", "IPv6 longest-prefix /48 overrides /32");
    check(agg.region_name(matcher.lookup("[2001:db8:abcd::1]")) == "JP", "Bracketed IPv6 matches");
    check(agg.region_name(matcher.lookup("2001:db9::1")) == "unknown", "Unmatched IPv6 -> unknown");
}

void test_path_referrer_ua_classifiers() {
    // Path normalization
    check(server::normalize_public_traffic_path("/") == "/", "Root path");
    check(server::normalize_public_traffic_path("/archive/") == "/archive", "Trim trailing slash");
    check(server::normalize_public_traffic_path("/articles/42?ref=x") == "/article/42", "Canonicalize /articles/42");
    check(server::normalize_public_traffic_path("/article/123") == "/article/123", "Canonical /article/123");
    check(server::normalize_public_traffic_path("/category/7") == "/category/7", "Canonical /category/7");
    check(server::normalize_public_traffic_path("/tag/9") == "/tag/9", "Canonical /tag/9");
    check(!server::normalize_public_traffic_path("/wp-login.php").has_value(), "Reject scanner path");
    check(!server::normalize_public_traffic_path("/admin/site").has_value(), "Reject admin path");
    check(!server::normalize_public_traffic_path("/article/0").has_value(), "Reject zero article id");

    // Feed classification
    check(server::classify_feed_path("/feed/rss.xml") == "rss", "RSS feed");
    check(server::classify_feed_path("/atom.xml") == "atom", "Atom feed");
    check(server::classify_feed_path("/feed/feed.json") == "json", "JSON feed");
    check(!server::classify_feed_path("/article/1").has_value(), "Non-feed path");

    // Referrer classification
    auto r_direct = server::classify_referrer("", "blog.example.com");
    check(r_direct.channel == server::TrafficChannel::Direct && r_direct.domain == "direct", "Empty referer -> direct");
    auto r_self = server::classify_referrer("https://www.blog.example.com/archive?page=2", "blog.example.com");
    check(r_self.channel == server::TrafficChannel::Direct && r_self.domain == "direct", "Same-origin referer -> direct");
    auto r_search = server::classify_referrer("https://www.google.com/search?q=fsusblog", "blog.example.com");
    check(r_search.channel == server::TrafficChannel::Search && r_search.domain == "google.com", "Google -> search, strips path/query/www");
    auto r_ext = server::classify_referrer("https://github.com/Ozwasyd/FsusBlogV3/issues/1", "blog.example.com");
    check(r_ext.channel == server::TrafficChannel::Referral && r_ext.domain == "github.com", "GitHub -> referral domain only");
    auto r_search_again = server::classify_referrer("https://www.google.com/search?q=fsusblog", "blog.example.com");
    check(r_search_again.channel == server::TrafficChannel::Search && r_search_again.domain == "google.com",
          "Repeated Google referer reuses the previous classification");
    auto r_direct_again = server::classify_referrer("", "blog.example.com");
    check(r_direct_again.channel == server::TrafficChannel::Direct && r_direct_again.domain == "direct",
          "A different referer replaces the cached classification");

    // UA classification
    auto u_chrome = server::classify_user_agent("Mozilla/5.0 (Macintosh; Intel Mac OS X 10_15_7) AppleWebKit/537.36 Chrome/131.0.0.0 Safari/537.36");
    check(!u_chrome.is_bot && u_chrome.device == server::TrafficDevice::Desktop && u_chrome.browser == server::TrafficBrowser::Chrome, "Desktop Chrome");
    auto u_iphone = server::classify_user_agent("Mozilla/5.0 (iPhone; CPU iPhone OS 18_0 like Mac OS X) AppleWebKit/605.1.15 Version/18.0 Mobile/15E148 Safari/604.1");
    check(!u_iphone.is_bot && u_iphone.device == server::TrafficDevice::Mobile && u_iphone.browser == server::TrafficBrowser::Safari, "Mobile Safari");
    auto u_bot = server::classify_user_agent("Mozilla/5.0 (compatible; Googlebot/2.1; +http://www.google.com/bot.html)");
    check(u_bot.is_bot && u_bot.browser == server::TrafficBrowser::Bot, "Googlebot classified as bot");
    auto u_feed = server::classify_user_agent("NetNewsWire (RSS Reader; https://netnewswire.com/)");
    check(u_feed.is_bot && u_feed.browser == server::TrafficBrowser::FeedReader, "NetNewsWire classified as feed reader");
    auto u_chrome_again = server::classify_user_agent("Mozilla/5.0 (Macintosh; Intel Mac OS X 10_15_7) AppleWebKit/537.36 Chrome/131.0.0.0 Safari/537.36");
    check(!u_chrome_again.is_bot && u_chrome_again.device == server::TrafficDevice::Desktop &&
              u_chrome_again.browser == server::TrafficBrowser::Chrome,
          "Repeated Chrome User-Agent reuses the previous classification");
    auto u_iphone_again = server::classify_user_agent("Mozilla/5.0 (iPhone; CPU iPhone OS 18_0 like Mac OS X) AppleWebKit/605.1.15 Version/18.0 Mobile/15E148 Safari/604.1");
    check(!u_iphone_again.is_bot && u_iphone_again.device == server::TrafficDevice::Mobile &&
              u_iphone_again.browser == server::TrafficBrowser::Safari,
          "A different User-Agent replaces the cached classification");
}

void test_user_agent_matches_independent_reference() {
    using server::TrafficBrowser;
    using server::TrafficClientInfo;
    using server::TrafficDevice;
    static constexpr std::string_view feed[] = {
        "feedly", "inoreader", "netnewswire", "freshrss", "miniflux", "reeder",
        "newsblur", "tiny tiny rss", "ttrss", "folo", "follow/", "feedbin",
        "bazqux", "the old reader", "feedfetcher", "rss",
    };
    static constexpr std::string_view bot[] = {
        "bot", "spider", "crawler", "slurp", "curl/", "wget/",
        "python-requests", "python-urllib", "httpx", "go-http-client", "axios/",
        "node-fetch", "undici", "scrapy", "headlesschrome", "playwright",
        "puppeteer", "lighthouse", "facebookexternalhit", "twitterbot",
        "linkedinbot", "discordbot", "telegrambot", "whatsapp", "slackbot",
        "applebot", "gptbot", "claudebot", "anthropic-ai", "bytespider",
        "uptime", "pingdom",
    };
    static constexpr std::string_view human[] = {
        "android", "mobile", "mobi", "ipad", "tablet", "iphone", "ipod", "windows phone",
        "windows", "macintosh", "mac os x", "linux", "x11", "cros",
        "edg/", "edga/", "edgios/", "edge/", "firefox/", "fxios/", "chrome/", "crios/",
        "chromium/", "safari/",
    };
    const auto reference = [](std::string_view ua) -> TrafficClientInfo {
        std::string lower(ua);
        for (char& c : lower) {
            if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
        }
        auto has_any = [&lower](std::span<const std::string_view> needles) {
            return std::ranges::any_of(needles, [&lower](std::string_view needle) {
                return lower.contains(needle);
            });
        };
        auto contains_any = [&](std::initializer_list<std::string_view> needles) {
            return has_any(needles);
        };

        if (lower.empty()) return {TrafficDevice::Other, TrafficBrowser::Bot, true};
        if (has_any(feed)) return {TrafficDevice::Other, TrafficBrowser::FeedReader, true};
        if (has_any(bot)) return {TrafficDevice::Other, TrafficBrowser::Bot, true};
        const bool mobile = contains_any({"mobile", "mobi"});
        TrafficDevice device = TrafficDevice::Other;
        if (contains_any({"ipad", "tablet"}) || (lower.contains("android") && !mobile)) {
            device = TrafficDevice::Tablet;
        } else if (mobile || contains_any({"iphone", "ipod", "windows phone"})) {
            device = TrafficDevice::Mobile;
        } else if (contains_any({"windows", "macintosh", "mac os x", "linux", "x11", "cros"})) {
            device = TrafficDevice::Desktop;
        }
        TrafficBrowser browser = TrafficBrowser::Other;
        if (contains_any({"edg/", "edga/", "edgios/", "edge/"})) {
            browser = TrafficBrowser::Edge;
        } else if (contains_any({"firefox/", "fxios/"})) {
            browser = TrafficBrowser::Firefox;
        } else if (contains_any({"chrome/", "crios/", "chromium/"})) {
            browser = TrafficBrowser::Chrome;
        } else if (lower.contains("safari/")) {
            browser = TrafficBrowser::Safari;
        }
        return {device, browser, false};
    };
    auto require_match = [&](std::string_view ua) {
        const auto expected = reference(ua);
        const auto actual = server::classify_user_agent(ua);
        if (actual.device != expected.device || actual.browser != expected.browser ||
            actual.is_bot != expected.is_bot) {
            require(false, std::format("Unexpected traffic classification for User-Agent '{}'", ua));
        }
    };

    for (std::string_view ua : {
        "", "Mozilla/5.0 (Android; iPhone) Chrome/131.0 Safari/537.36",
        "Mozilla/5.0 (Android; Tablet; Mobile) Firefox/126.0",
        "Mozilla/5.0 (X11; CrOS) Chrome/131.0 Safari/537.36 Edg/131.0",
        "Mozilla/5.0 (Macintosh) HeadlessChrome/131.0 Safari/537.36",
        "Mozilla/5.0 (Linux) DiscordBot/1.0 Feedly/1.0",
        "ExampleClient/1.0 (compatible; x11) Firefox/126.0 Chrome/131.0",
    }) {
        require_match(ua);
    }

    std::vector<std::string_view> products;
    for (const std::span<const std::string_view> group :
         {std::span<const std::string_view>(feed), std::span<const std::string_view>(bot),
          std::span<const std::string_view>(human)}) {
        products.insert(products.end(), group.begin(), group.end());
    }
    for (auto product : products) require_match(product);

    // Exercise all byte values including NUL/high-bit bytes and cache hit/miss
    // boundaries. A one-byte mutation at any position must never reuse the
    // previous value's result (in particular across a SIMD block or tail).
    for (std::size_t n : {0u, 1u, 2u, 3u, 4u, 7u, 8u, 15u, 16u, 17u, 31u, 32u,
                          33u, 63u, 64u, 65u, 127u, 128u, 129u, 255u, 256u, 257u, 513u}) {
        std::string ua(n, '!');
        require_match(ua);
        require_match(ua);
        if (n >= 3) {
            for (std::size_t pos = 0; pos + 3 <= n; ++pos) {
                ua.replace(pos, 3, "bot");
                require_match(ua);
                require_match(ua);
                ua[pos + 2] = '!';
                require_match(ua);
                ua.replace(pos, 3, "!!!");
                require_match(ua);
            }
        }
    }
    for (unsigned byte = 0; byte < 256; ++byte) {
        for (std::size_t pos : {0u, 15u, 16u, 31u, 63u, 64u, 127u, 255u}) {
            std::string ua(256, '!');
            ua.replace(pos >= 253 ? 253 : pos, 3, "bot");
            require_match(ua);
            ua[pos] = static_cast<char>(byte);
            require_match(ua);
            require_match(ua);
        }
    }

    std::minstd_rand rng(5461);
    for (int run = 0; run < 1024; ++run) {
        std::string ua = "ExampleClient/1.0 (compatible";
        const auto count = rng() % 12;
        for (std::minstd_rand::result_type i = 0; i < count; ++i) {
            ua += "; ";
            for (char c : products[rng() % products.size()]) {
                if (c >= 'a' && c <= 'z' && (rng() & 1) != 0) c -= 'a' - 'A';
                ua += c;
            }
        }
        ua += ")";
        require_match(ua);
    }
}

void test_aggregator_and_admin_exclusion_tracker() {
    server::SiteTrafficAggregator agg;
    const std::size_t sh_idx = agg.register_region("CN-SH");

    // Same visitor visits / (SSR) then /article/1 (SPA) -> 2 PV, 1 UV, 1 referrer
    server::TrafficObservation entry{};
    entry.region_idx = sh_idx;
    entry.path = "/";
    entry.domain = "github.com";
    entry.remote_ip = "192.0.2.9";
    entry.channel = server::TrafficChannel::Referral;
    entry.device = server::TrafficDevice::Desktop;
    entry.browser = server::TrafficBrowser::Chrome;
    entry.is_bot = false;
    entry.record_referrer = true;
    agg.record_observation_at(entry, 20000, 480005);

    server::TrafficObservation spa = entry;
    spa.path = "/article/1";
    spa.domain = "";
    spa.record_referrer = false;
    agg.record_observation_at(spa, 20000, 480005);

    const std::size_t us_idx = agg.register_region("US");
    server::TrafficObservation bot_art{};
    bot_art.region_idx = us_idx;
    bot_art.path = "/article/1";
    bot_art.domain = "direct";
    bot_art.remote_ip = "203.0.113.5";
    bot_art.channel = server::TrafficChannel::Direct;
    bot_art.device = server::TrafficDevice::Other;
    bot_art.browser = server::TrafficBrowser::Bot;
    bot_art.is_bot = true;
    bot_art.record_referrer = false;
    agg.record_observation_at(bot_art, 20000, 480005);

    server::DrainedTrafficBatch batch;
    require(agg.drain_all_pending(batch), "Batch drained non-empty");
    require(batch.daily_summaries.size() == 2, "Human + bot daily summaries");
    bool saw_human_summary = false;
    for (const auto& ds : batch.daily_summaries) {
        if (!ds.is_bot) {
            saw_human_summary = true;
            check(ds.views == 2, "2 total human PV across entry + SPA");
            check(ds.hll.estimate() == 1, "1 deduplicated human UV for same visitor");
        }
    }
    check(saw_human_summary, "Human daily summary present");
    check(batch.paths.size() == 3, "Paths /, /article/1 (human), and /article/1 (bot) recorded");
    require(batch.referrers.size() == 1, "Only entry referrer recorded (no SPA double-count)");
    check(batch.referrers[0].domain == "github.com" && batch.referrers[0].views == 1, "github.com count = 1");
    require(batch.article_regions.size() == 2, "Per-article region rows recorded for /article/1 human + bot only");
    bool saw_ar_human = false, saw_ar_bot = false;
    for (const auto& ar : batch.article_regions) {
        if (ar.article_id == 1 && ar.region == "CN-SH" && !ar.is_bot && ar.views == 1) saw_ar_human = true;
        if (ar.article_id == 1 && ar.region == "US" && ar.is_bot && ar.views == 1) saw_ar_bot = true;
    }
    check(saw_ar_human && saw_ar_bot, "Article region rows preserve article_id, region, and is_bot separation");

    // Admin session digest wait-free RCU tracker
    server::AdminSessionDigestTracker tracker;
    server::AdminSessionDigestTracker::Digest d1{};
    d1[0] = 0xAA;
    server::AdminSessionDigestTracker::Digest d2{};
    d2[0] = 0xBB;
    check(!tracker.contains(d1), "Empty tracker contains nothing");
    tracker.mark_active(d1);
    tracker.mark_active(d2);
    check(tracker.contains(d1) && tracker.contains(d2), "Marked admin digests found");
    tracker.evict(d1);
    check(!tracker.contains(d1) && tracker.contains(d2), "Evicted digest removed immediately");
    tracker.replace_all({d1});
    check(tracker.contains(d1) && !tracker.contains(d2), "replace_all swaps active set atomically");

    const std::string token_a(64, 'a');
    const std::string token_b(64, 'b');
    const auto first = server::reuse_session_token_digest_384(token_a);
    const auto again = server::reuse_session_token_digest_384(token_a);
    const auto other = server::reuse_session_token_digest_384(token_b);
    const auto restored = server::reuse_session_token_digest_384(token_a);
    require(first && again && other && restored, "Session digest reuse returns a digest for valid tokens");
    check(*first == *again && *first == crypto::hash_session_token_384(token_a),
          "Repeated session tokens reuse the same SHA-384 digest");
    check(*other == crypto::hash_session_token_384(token_b) && *other != *first,
          "A different session token replaces the cached digest");
    check(*restored == *first, "Returning to the previous session token recomputes the matching digest");
    check(!server::reuse_session_token_digest_384(""), "An empty session token is rejected");
}

const fsus::test::Registrar reg_hll{"traffic", "hll4096_accuracy_and_merge", fsus::test::Tier::Fast, test_hll4096_accuracy_and_merge};
const fsus::test::Registrar reg_v6{"traffic", "ipv6_cidr_and_region_matcher", fsus::test::Tier::Fast, test_ipv6_cidr_and_region_matcher};
const fsus::test::Registrar reg_cls{"traffic", "path_referrer_ua_classifiers", fsus::test::Tier::Fast, test_path_referrer_ua_classifiers};
const fsus::test::Registrar reg_ua{"traffic", "user_agent_matches_reference", fsus::test::Tier::Fast, test_user_agent_matches_independent_reference};
const fsus::test::Registrar reg_agg{"traffic", "aggregator_and_admin_exclusion", fsus::test::Tier::Fast, test_aggregator_and_admin_exclusion_tracker};

} // namespace
