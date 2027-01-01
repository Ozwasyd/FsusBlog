module fsus.server.context;

import std;
import fsus.types;
import fsus.sys;
import fsus.secure_mem;
import fsus.crypto;
import fsus.drbg;
import fsus.pqc;
import fsus.pkcs11;
import fsus.keystore;
import fsus.zip;
import fsus.json;
import fsus.markdown;
import fsus.aeds;
import fsus.contracts;
import fsus.pg;
import fsus.http;

namespace fsus::server {

struct PublicArticleSfc {
    struct Style {
        std::string url;
        PrecompressedBlob body;
    };
    struct Font {
        std::string url;
        std::vector<std::uint8_t> body;
    };

    std::optional<std::int32_t> article_id;
    bool editor_prewarm;
    bool has_neighbor_slot;
    bool has_backdrop_slot;
    std::string version;
    std::string shell;
    std::string fragment;
    std::string enhancement_url;
    PrecompressedBlob enhancement;
    std::vector<Style> styles;
    std::vector<Font> fonts;
};

namespace {

[[nodiscard]] bool parse_env_bool(std::string_view name, bool def) {
    auto v = sys::getenv_opt(name);
    if (!v || v->empty()) return def;
    if (*v == "1" || *v == "true" || *v == "TRUE" || *v == "yes") return true;
    if (*v == "0" || *v == "false" || *v == "FALSE" || *v == "no") return false;
    throw std::runtime_error(std::format("Invalid boolean environment variable {}.", name));
}

struct ParsedOrigin {
    std::string normalized;
    std::string scheme;
    std::string authority;
    std::string host_only;
};

[[nodiscard]] ParsedOrigin parse_origin_strict(std::string_view raw, std::string_view var_name) {
    auto sep = raw.find("://");
    if (sep == std::string_view::npos) {
        throw std::runtime_error(std::format("{} must be an explicit origin.", var_name));
    }
    std::string scheme(raw.substr(0, sep));
    for (char& c : scheme) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    if (scheme != "http" && scheme != "https") {
        throw std::runtime_error(std::format("{} must use http or https scheme.", var_name));
    }
    std::string_view rest = raw.substr(sep + 3);
    while (!rest.empty() && rest.back() == '/') rest.remove_suffix(1);
    if (rest.empty() || rest.contains('/') || rest.contains('?') || rest.contains('#') || rest.contains('@')) {
        throw std::runtime_error(std::format("{} must not contain path, query, fragment, or userinfo.", var_name));
    }
    std::string authority(rest);
    std::string host_only = authority;
    if (authority.front() == '[') {
        auto rb = authority.find(']');
        if (rb == std::string::npos) throw std::runtime_error(std::format("Invalid IPv6 host in {}.", var_name));
        host_only = authority.substr(1, rb - 1);
    } else if (auto col = authority.rfind(':'); col != std::string::npos) {
        host_only = authority.substr(0, col);
    }
    return ParsedOrigin{
        std::format("{}://{}", scheme, authority),
        std::move(scheme),
        std::move(authority),
        std::move(host_only),
    };
}

[[nodiscard]] std::optional<std::array<std::uint8_t, 32>> read_env_key32_hex(std::string_view name) {
    auto v = sys::getenv_opt(name);
    if (!v || v->empty()) return std::nullopt;
    auto bytes = from_hex(*v, false);
    if (!bytes || bytes->size() != 32) {
        throw std::runtime_error(std::format("{} must be 64 hexadecimal characters (32 bytes).", name));
    }
    std::array<std::uint8_t, 32> arr{};
    std::memcpy(arr.data(), bytes->data(), 32);
    return arr;
}

[[nodiscard]] std::optional<std::array<std::uint8_t, 48>> read_env_key48_hex(std::string_view name) {
    auto v = sys::getenv_opt(name);
    if (!v || v->empty()) return std::nullopt;
    auto bytes = from_hex(*v, false);
    if (!bytes || bytes->size() != 48) {
        throw std::runtime_error(std::format("{} must be 96 hexadecimal characters (48 bytes).", name));
    }
    std::array<std::uint8_t, 48> arr{};
    std::memcpy(arr.data(), bytes->data(), 48);
    return arr;
}

[[nodiscard]] std::string xml_escape(std::string_view raw) {
    return http::html_escape(raw);
}

inline void append_xml_escaped(std::string& dst, std::string_view raw) {
    const char* const p = raw.data();
    const std::size_t n = raw.size();
    std::size_t last = 0;
    for (std::size_t i = 0; i < n; ++i) {
        const char c = p[i];
        if (c == '&' || c == '<' || c == '>' || c == '"' || c == '\'') [[unlikely]] {
            if (i > last) dst.append(p + last, i - last);
            switch (c) {
                case '&':  dst.append("&amp;", 5); break;
                case '<':  dst.append("&lt;", 4); break;
                case '>':  dst.append("&gt;", 4); break;
                case '"':  dst.append("&quot;", 6); break;
                case '\'': dst.append("&#39;", 5); break;
                default: break;
            }
            last = i + 1;
        }
    }
    if (last < n) dst.append(p + last, n - last);
}

template <std::integral T>
inline void append_dec(std::string& dst, T v) {
    char buf[32];
    auto [ptr, ec] = std::to_chars(buf, buf + sizeof(buf), v);
    (void)ec;
    dst.append(buf, static_cast<std::size_t>(ptr - buf));
}

[[nodiscard]] std::string format_rfc3339(std::int64_t unix_ms) {
    using namespace std::chrono;
    const sys_time<milliseconds> time{milliseconds{unix_ms}};
    // Use the same millisecond precision as the generic formatter. Preserve its
    // year formatting outside the four-digit range.
    constexpr sys_days first = year{0}/January/1;
    constexpr sys_days limit = year{10000}/January/1;
    if (time < first || time >= limit) return format_iso8601_utc(unix_ms);

    const auto day_point = floor<days>(time);
    const year_month_day date{day_point};
    const hh_mm_ss clock{time - day_point};
    auto y = static_cast<unsigned>(static_cast<int>(date.year()));
    auto ms = static_cast<unsigned>(clock.subseconds().count());
    char result[] = "0000-00-00T00:00:00.000Z";
    auto put2 = [&result](int i, unsigned n) {
        result[i] = static_cast<char>('0' + n / 10);
        result[i + 1] = static_cast<char>('0' + n % 10);
    };
    put2(0, y / 100);
    put2(2, y % 100);
    put2(5, static_cast<unsigned>(date.month()));
    put2(8, static_cast<unsigned>(date.day()));
    put2(11, static_cast<unsigned>(clock.hours().count()));
    put2(14, static_cast<unsigned>(clock.minutes().count()));
    put2(17, static_cast<unsigned>(clock.seconds().count()));
    result[20] = static_cast<char>('0' + ms / 100);
    put2(21, ms % 100);
    return std::string(result, sizeof(result) - 1);
}

[[nodiscard]] std::string format_rfc2822(std::int64_t unix_ms) {
    using namespace std::chrono;
    const sys_seconds time{floor<seconds>(milliseconds{unix_ms})};
    constexpr sys_days first = year{0}/January/1;
    constexpr sys_days limit = year{10000}/January/1;
    if (time < first || time >= limit) {
        return std::format("{:%a, %d %b %Y %H:%M:%S +0000}", time);
    }

    const auto day_point = floor<days>(time);
    const year_month_day date{day_point};
    const hh_mm_ss clock{time - day_point};
    constexpr std::string_view weekdays = "SunMonTueWedThuFriSat";
    constexpr std::string_view months = "JanFebMarAprMayJunJulAugSepOctNovDec";
    const auto y = static_cast<unsigned>(static_cast<int>(date.year()));
    char result[] = "Sun, 00 Jan 0000 00:00:00 +0000";
    std::memcpy(result, weekdays.data() + 3 * weekday{day_point}.c_encoding(), 3);
    std::memcpy(result + 8, months.data() + 3 * (static_cast<unsigned>(date.month()) - 1), 3);
    auto put2 = [&result](int i, unsigned n) {
        result[i] = static_cast<char>('0' + n / 10);
        result[i + 1] = static_cast<char>('0' + n % 10);
    };
    put2(5, static_cast<unsigned>(date.day()));
    put2(12, y / 100);
    put2(14, y % 100);
    put2(17, static_cast<unsigned>(clock.hours().count()));
    put2(20, static_cast<unsigned>(clock.minutes().count()));
    put2(23, static_cast<unsigned>(clock.seconds().count()));
    return std::string(result, sizeof(result) - 1);
}

[[nodiscard]] constexpr std::int64_t sitemap_day(std::int64_t ms) noexcept {
    return ms > 0 ? ms / 86'400'000 : -1;
}

[[nodiscard]] constexpr bool same_sitemap_day(std::int64_t left, std::int64_t right) noexcept {
    return left == right || sitemap_day(left) == sitemap_day(right);
}

// Sitemap rows only need a UTC day. Keep the most recent day on the stack so
// consecutive articles on that day can share the conversion.
class SitemapDates {
public:
    void append(std::string& out, std::int64_t positive_ms) {
        using namespace std::chrono;
        const auto day = sitemap_day(positive_ms);
        constexpr auto limit = sys_days{year{10000}/January/1}.time_since_epoch().count();
        if (day >= limit) {
            out += format_rfc3339(positive_ms).substr(0, 10);
            return;
        }
        if (day != day_) {
            const year_month_day date{sys_days{days{day}}};
            auto put2 = [this](std::size_t i, unsigned n) {
                text_[i] = static_cast<char>('0' + n / 10);
                text_[i + 1] = static_cast<char>('0' + n % 10);
            };
            const auto y = static_cast<unsigned>(static_cast<int>(date.year()));
            put2(0, y / 100);
            put2(2, y % 100);
            put2(5, static_cast<unsigned>(date.month()));
            put2(8, static_cast<unsigned>(date.day()));
            day_ = day;
        }
        out.append(text_, sizeof(text_) - 1);
    }

private:
    std::int64_t day_ = -1;
    char text_[11] = "0000-00-00";
};
constexpr std::size_t kMinimumPrecompressedBytes = 1024;
constexpr std::size_t kMaximumPrecompressedBytes = 4 * 1024 * 1024;
constexpr std::size_t kLargeArticleDetailGzipBytes = 256 * 1024;
constexpr std::size_t kArticleDetailViewsOffset = wire::Aeds::HeaderSize +
    wire::layouts::ArticleDetailHeaderSize + wire::layouts::ArticleViewsOffset;
constexpr std::size_t kArticleDetailViewsPrefixBytes = kArticleDetailViewsOffset + sizeof(std::int32_t);
static_assert(kArticleDetailViewsPrefixBytes < kLargeArticleDetailGzipBytes);

[[nodiscard]] std::vector<std::uint8_t> maybe_precompress_gzip(std::span<const std::uint8_t> raw, int level = 1) {
    if (raw.size() < kMinimumPrecompressedBytes || raw.size() > kMaximumPrecompressedBytes) return {};
    auto gz = zip::gzip_compress(raw, level);
    if (gz.size() + 64 < raw.size()) return gz;
    return {};
}

[[nodiscard]] std::vector<std::uint8_t> precompress_warm_article_detail_gzip(std::span<const std::uint8_t> raw) {
    if (raw.size() < kLargeArticleDetailGzipBytes || raw.size() > kMaximumPrecompressedBytes) {
        return maybe_precompress_gzip(raw);
    }
    auto gzip = zip::gzip_compress_adaptive(raw);
    if (gzip.size() + 64 < raw.size()) return gzip;
    return {};
}

[[nodiscard]] PrecompressedBlob make_precompressed(std::vector<std::uint8_t> raw, int level = 1) {
    PrecompressedBlob b;
    b.gzip = maybe_precompress_gzip(raw, level);
    b.raw = std::move(raw);
    return b;
}

[[nodiscard]] PrecompressedBlob make_precompressed_view(std::string_view sv, int level = 1) {
    PrecompressedBlob b;
    const auto span = as_bytes(sv);
    b.gzip = maybe_precompress_gzip(span, level);
    b.raw.assign(span.begin(), span.end());
    return b;
}

[[nodiscard]] std::uint64_t cached_available_memory_bytes() noexcept {
    static std::atomic<std::int64_t> last_probe_ns{0};
    static std::atomic<std::uint64_t> cached_bytes{0};
    const std::int64_t now = monotonic_ns();
    const std::int64_t prev = last_probe_ns.load(std::memory_order_relaxed);
    if (prev != 0 && (now - prev) < 30'000'000'000LL) [[likely]] {
        const std::uint64_t val = cached_bytes.load(std::memory_order_relaxed);
        if (val > 0) return val;
    }
    const std::uint64_t fresh = sys::available_memory_bytes();
    cached_bytes.store(fresh, std::memory_order_relaxed);
    last_probe_ns.store(now, std::memory_order_relaxed);
    return fresh;
}

[[nodiscard]] std::array<std::uint8_t, 48> compute_article_artifact_metadata_fingerprint(
    const contracts::PublishedArticleRecord& a,
    std::string_view site_title,
    std::string_view base_url) noexcept {
    crypto::Sha384 h;
    auto feed_i32 = [&](std::int32_t v) { std::uint8_t b[4]; write_i32_le(b, v); h.update(b); };
    auto feed_i64 = [&](std::int64_t v) { std::uint8_t b[8]; write_i64_le(b, v); h.update(b); };
    auto feed_str = [&](std::string_view sv) { feed_i32(static_cast<std::int32_t>(sv.size())); if (!sv.empty()) h.update(sv); };
    feed_i32(a.id);
    feed_i64(a.revision);
    feed_i32(a.revision_no);
    feed_i64(a.published_generation);
    feed_i32(a.publication_no);
    feed_i32(a.views);
    feed_i64(a.created_at_ms);
    feed_i64(a.scheduled_at_ms);
    feed_i64(a.published_at_ms);
    feed_i64(a.updated_at_ms);
    feed_i32(a.category_id);
    feed_str(a.category_name);
    feed_str(a.title());
    feed_str(a.summary());
    feed_str(a.cover_url);
    feed_i32(static_cast<std::int32_t>(a.backdrop_pack.size()));
    if (!a.backdrop_pack.empty()) h.update(a.backdrop_pack);
    feed_str(site_title);
    feed_str(base_url);
    feed_i32(static_cast<std::int32_t>(a.tags.size()));
    for (const auto& t : a.tags) { feed_i32(t.id); feed_str(t.name); }
    feed_i32(a.rights ? 1 : 0);
    if (a.rights) {
        const auto& rights = *a.rights;
        feed_i64(rights.snapshot_id);
        feed_i32((rights.enabled ? 1 : 0) | (rights.allow_code_copy ? 2 : 0) |
                 (rights.show_public_badge ? 4 : 0) | (rights.proof_binding_enabled ? 8 : 0));
        feed_i32(rights.copyright_year);
        feed_i32(rights.max_excerpt_chars);
        feed_str(rights.license_type);
        feed_str(rights.copyright_holder);
        feed_str(rights.rights_statement);
        feed_str(rights.attribution_template);
        feed_str(rights.copy_policy);
    }
    return h.finalize();
}

[[nodiscard]] bool seo_settings_equal(
    const contracts::PublicSeoSettings& a,
    const contracts::PublicSeoSettings& b) noexcept {
    return a.revision == b.revision &&
           a.title == b.title &&
           a.description == b.description &&
           a.keywords == b.keywords &&
           a.author == b.author &&
           a.og_image == b.og_image &&
           a.base_url == b.base_url &&
           a.favicon_svg_url == b.favicon_svg_url &&
           a.favicon_ico_url == b.favicon_ico_url &&
           a.favicon_png_url == b.favicon_png_url &&
           a.apple_touch_icon_url == b.apple_touch_icon_url &&
           a.manifest_name == b.manifest_name &&
           a.manifest_short_name == b.manifest_short_name &&
           a.pwa_icon_192_url == b.pwa_icon_192_url &&
           a.pwa_icon_512_url == b.pwa_icon_512_url &&
           a.pwa_maskable_icon_url == b.pwa_maskable_icon_url &&
           a.theme_color == b.theme_color &&
           a.background_color == b.background_color &&
           a.site_logo_url == b.site_logo_url &&
           a.site_logo_dark_url == b.site_logo_dark_url &&
           a.site_wordmark_url == b.site_wordmark_url &&
           a.admin_logo_url == b.admin_logo_url &&
           a.admin_collapsed_icon_url == b.admin_collapsed_icon_url &&
           a.login_logo_url == b.login_logo_url &&
           a.login_icon_url == b.login_icon_url;
}

[[nodiscard]] bool compliance_settings_equal(
    const contracts::PublicComplianceSettings& a,
    const contracts::PublicComplianceSettings& b) noexcept {
    return a.revision == b.revision &&
           a.enabled == b.enabled &&
           a.copyright_start_year == b.copyright_start_year &&
           a.region_mode == b.region_mode &&
           a.copyright_owner == b.copyright_owner &&
           a.copyright_text == b.copyright_text &&
           a.content_license_name == b.content_license_name &&
           a.content_license_url == b.content_license_url &&
           a.icp_record_number == b.icp_record_number &&
           a.icp_record_url == b.icp_record_url &&
           a.police_record_number == b.police_record_number &&
           a.police_record_url == b.police_record_url &&
           a.police_badge_icon_url == b.police_badge_icon_url &&
           a.operator_name == b.operator_name &&
           a.contact_email == b.contact_email;
}

[[nodiscard]] bool article_artifact_meta_equal_except_views(
    const contracts::PublishedArticleRecord& a,
    const contracts::PublishedArticleRecord& b) noexcept {
    if (a.id != b.id || a.revision != b.revision || a.revision_no != b.revision_no ||
        a.published_generation != b.published_generation || a.publication_no != b.publication_no ||
        a.created_at_ms != b.created_at_ms || a.scheduled_at_ms != b.scheduled_at_ms ||
        a.published_at_ms != b.published_at_ms || a.updated_at_ms != b.updated_at_ms ||
        a.category_id != b.category_id || a.category_name != b.category_name ||
        a.cover_url != b.cover_url || a.backdrop_pack != b.backdrop_pack || a.tags.size() != b.tags.size() ||
        static_cast<bool>(a.rights) != static_cast<bool>(b.rights)) {
        return false;
    }
    for (std::size_t i = 0; i < a.tags.size(); ++i) {
        if (a.tags[i].id != b.tags[i].id || a.tags[i].name != b.tags[i].name) return false;
    }
    if (a.rights && a.rights != b.rights) {
        const auto& ra = *a.rights;
        const auto& rb = *b.rights;
        if (ra.snapshot_id != rb.snapshot_id || ra.enabled != rb.enabled ||
            ra.allow_code_copy != rb.allow_code_copy || ra.show_public_badge != rb.show_public_badge ||
            ra.proof_binding_enabled != rb.proof_binding_enabled ||
            ra.copyright_year != rb.copyright_year || ra.max_excerpt_chars != rb.max_excerpt_chars ||
            ra.license_type != rb.license_type || ra.copyright_holder != rb.copyright_holder ||
            ra.rights_statement != rb.rights_statement ||
            ra.attribution_template != rb.attribution_template || ra.copy_policy != rb.copy_policy) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] bool article_artifact_meta_equal(
    const contracts::PublishedArticleRecord& a,
    const contracts::PublishedArticleRecord& b) noexcept {
    return a.views == b.views && article_artifact_meta_equal_except_views(a, b);
}

[[nodiscard]] std::shared_ptr<const PublishedArticleArtifact> refresh_article_artifact_views(
    const PublishedArticleArtifact& old,
    const contracts::PublishedArticleRecord& article,
    std::string_view site_title,
    std::string_view base_url) {
    auto updated = std::make_shared<PublishedArticleArtifact>();
    updated->fingerprint = compute_article_artifact_metadata_fingerprint(article, site_title, base_url);
    updated->has_cover = old.has_cover;
    updated->sfc_requested = old.sfc_requested;
    updated->detail_aeds = old.detail_aeds;
    updated->page_html = old.page_html;
    updated->page_html_gzip = old.page_html_gzip;
    auto& raw = updated->detail_aeds;
    auto& gzip = updated->detail_aeds_gzip;
    write_i32_le(raw.data() + kArticleDetailViewsOffset, article.views);
    wire::Aeds::seal_in_place(raw, wire::FrameType::ArticleDetail);

    constexpr std::size_t suffix_offset = zip::GzipStoredPrefixOffset + kArticleDetailViewsPrefixBytes;
    if (old.detail_gzip_has_views_prefix && old.detail_aeds_gzip.size() > suffix_offset + zip::GzipTrailerSize) {
        gzip = old.detail_aeds_gzip;
        // The stored block contains the views field and the AEDS checksum. The gzip ISIZE is unchanged.
        std::memcpy(gzip.data() + zip::GzipStoredPrefixOffset, raw.data(), kArticleDetailViewsPrefixBytes);
        write_u32_le(gzip.data() + gzip.size() - zip::GzipTrailerSize, zip::crc32(raw));
        updated->detail_gzip_has_views_prefix = true;
        return updated;
    }
    if (!old.detail_gzip_has_views_prefix && !old.detail_gzip_views_prefix_rejected) {
        auto split = zip::gzip_compress_adaptive_with_stored_prefix(raw, kArticleDetailViewsPrefixBytes);
        if (!split.empty() && split.size() + 64 < raw.size()) {
            gzip = std::move(split);
            updated->detail_gzip_has_views_prefix = true;
            return updated;
        }
    }
    updated->detail_gzip_views_prefix_rejected = true;
    gzip = precompress_warm_article_detail_gzip(raw);
    return updated;
}

void replace_first_substr(std::string& doc, std::string_view needle, std::string_view replacement) {
    if (const auto pos = doc.find(needle); pos != std::string::npos) {
        doc.replace(pos, needle.size(), replacement);
    }
}

[[nodiscard]] std::string load_web_template_html(const SiteCapabilities& caps) {
    static constexpr std::string_view kFallbackTemplate =
        "<!doctype html><html lang=\"en\"><head><meta charset=\"UTF-8\">"
        "<meta name=\"viewport\" content=\"width=device-width, initial-scale=1, viewport-fit=cover\">"
        "<title>Fsu's Blog</title></head><body><div id=\"app\"><!--fsus-public-content--></div></body></html>";
    std::string raw(kFallbackTemplate);
    if (!caps.web_dist_dir.empty()) {
        if (auto dir = sys::DirFd::try_open_dir(caps.web_dist_dir, false)) {
            std::size_t file_size = 0;
            if (auto f = dir->try_open_readonly_no_follow("index.html", &file_size);
                f && file_size > 0 && file_size <= 512 * 1024) {
                try {
                    auto bytes = f->read_all(512 * 1024);
                    std::string candidate(reinterpret_cast<const char*>(bytes.data()), bytes.size());
                    if (candidate.find("</head>") != std::string::npos &&
                        candidate.find("<!--fsus-public-content-->") != std::string::npos) {
                        raw = std::move(candidate);
                    }
                } catch (...) {}
            }
        }
    }

    // Inject static capability markers before </head> (V2 WebPages.PrepareTemplate parity)
    std::string markers;
    if (caps.public_search_mode == PublicSearchMode::Auto) {
        markers += "<meta name=\"fsus-public-search-mode\" content=\"auto\">";
    } else if (caps.public_search_mode == PublicSearchMode::Local) {
        markers += "<meta name=\"fsus-public-search-mode\" content=\"local\">";
    }
    if (!caps.author_plugin_preview_id.empty() || !caps.platform_plugin_root.empty()) {
        markers += "<meta name=\"fsus-author-plugin-preview\" content=\"1\">";
    }
    if (caps.document_export_tasks) {
        markers += "<meta name=\"fsus-document-export-tasks\" content=\"1\">";
    }
    if (!caps.pdf_tool_root.empty()) {
        markers += "<meta name=\"fsus-pdf-export\" content=\"1\">";
    }
    if (caps.public_hot_articles) {
        markers += "<meta name=\"fsus-public-hot-articles\" content=\"1\">";
    }
    if (caps.article_read_proof) {
        markers += "<meta name=\"fsus-article-read-proof\" content=\"enabled\">";
    }
    if (caps.site_traffic_collect || caps.site_traffic) {
        markers += "<meta name=\"fsus-site-traffic\" content=\"enabled\">";
    }
    if (!markers.empty()) {
        if (auto pos = raw.find("</head>"); pos != std::string::npos) {
            raw.insert(pos, markers);
        }
    }
    return raw;
}

constexpr std::size_t kArticleSfcPrewarmLimit = 32;
constexpr std::size_t kArticleSfcMarkdownLimit = 64 * 1024;
constexpr std::size_t kArticleSfcHtmlLimit = 256 * 1024;
constexpr std::size_t kPublicChromeMetaLimit = 4096;
constexpr std::size_t kArticleSfcEnhancementLimit = 256 * 1024;
constexpr std::size_t kArticleSfcStyleRawBudget = 256 * 1024;
constexpr std::size_t kArticleSfcFontRawBudget = 96 * 1024;
constexpr std::size_t kLegacyArticleSfcSlotCount = 7;
constexpr std::size_t kNeighborArticleSfcSlotCount = 8;
constexpr std::size_t kBackdropArticleSfcSlotCount = 10;
constexpr std::array<std::pair<std::string_view, std::string_view>, 10> kArticleSfcSlots{{
    {"title", "text"}, {"date", "text"}, {"body", "trusted-html"}, {"coordinate", "text"},
    {"editor-prewarm", "text"}, {"taxonomy", "trusted-html"}, {"published-media", "text"},
    {"article-neighbors", "text"}, {"published-at", "text"}, {"backdrop", "trusted-html"},
}};

constexpr std::string_view sfc_slot_marker = "<!--fsus-slot:";

[[nodiscard]] bool sfc_hex_digest(std::string_view digest) {
    return digest.size() == 64 && std::ranges::all_of(digest, [](char c) {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
    });
}

[[nodiscard]] bool media_hex_digest_384(std::string_view digest) {
    return digest.size() == 96 && std::ranges::all_of(digest, [](char c) {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
    });
}

[[nodiscard]] bool sfc_asset_path(std::string_view path) {
    if (!path.starts_with("assets/sfc/")) return false;
    path.remove_prefix(std::string_view("assets/sfc/").size());
    return !path.empty() && !path.contains("..") && std::ranges::all_of(path, [](char c) {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') ||
               (c >= 'A' && c <= 'Z') || c == '-' || c == '_' || c == '.';
    });
}

[[nodiscard]] bool sfc_hashed_woff2(std::string_view path) noexcept {
    constexpr std::string_view prefix = "assets/sfc/";
    constexpr std::string_view extension = ".woff2";
    constexpr std::size_t hash_size = 8;
    if (!path.starts_with(prefix) || !path.ends_with(extension)) return false;
    path.remove_prefix(prefix.size());
    path.remove_suffix(extension.size());
    if (path.size() <= hash_size + 1 || path[path.size() - hash_size - 1] != '-') return false;
    const auto hash = path.substr(path.size() - hash_size);
    return std::ranges::all_of(hash, [](char c) {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') ||
               (c >= 'A' && c <= 'Z') || c == '-' || c == '_';
    });
}

[[nodiscard]] std::vector<std::uint8_t> read_sfc_file(
    std::string_view dist, std::string_view path, std::size_t limit) {
    auto file = sys::try_open_static_file(dist, path);
    if (!file || file->size > limit) throw std::runtime_error(std::format("Missing or oversized file {}", path));
    return file->file.read_all(limit);
}

[[nodiscard]] std::shared_ptr<const PublicArticleSfc> load_public_article_sfc(const SiteCapabilities& caps) {
    if (caps.public_article_sfc_id == 0) return {};
    try {
        constexpr std::string_view html = "sfc/public-article/template.html";
        auto bytes = read_sfc_file(caps.web_dist_dir, "sfc/public-article/manifest.json", 128 * 1024);
        auto manifest = json::parse({reinterpret_cast<const char*>(bytes.data()), bytes.size()});
        const auto* schema = manifest ? manifest->find("schema") : nullptr;
        if (!schema || !schema->is_int() || schema->as_i64() != 1 || manifest->str_or("entry") != "public-article" ||
            manifest->str_or("mode") != "static" || manifest->str_or("html") != html ||
            !manifest->find("client") || !manifest->find("client")->is_null()) {
            throw std::runtime_error("Expected the static public-article schema 1 manifest");
        }
        const auto version = manifest->str_or("version");
        json::Object identity;
        for (const auto& item : manifest->as_object()) {
            if (item.first != "version") identity.push_back(item);
        }
        if (!sfc_hex_digest(version) ||
            to_lower_hex(crypto::Sha256::hash(to_bytes(json::stringify(json::Value(std::move(identity)))))) != version) {
            throw std::runtime_error("Invalid public-article manifest version");
        }
        const auto* slots = manifest->find("slots");
        const auto* files = manifest->find("files");
        const auto* styles = manifest->find("styles");
        const auto enhancement_path = manifest->str_or("enhancement");
        const auto slot_count = slots && slots->is_object() ? slots->as_object().size() : 0;
        if (slot_count < kLegacyArticleSfcSlotCount || slot_count > kArticleSfcSlots.size() ||
            !files || !files->is_object() || !files->find(html) || files->as_object().size() > 256 ||
            !styles || !styles->is_array()) {
            throw std::runtime_error("Invalid public-article slots or files");
        }

        const auto fragment_bytes = read_sfc_file(caps.web_dist_dir, html, 512 * 1024);
        std::string fragment(fragment_bytes.begin(), fragment_bytes.end());
        auto matches_digest = [](std::span<const std::uint8_t> data, const json::Value& digest) {
            return sfc_hex_digest(digest.as_str()) && to_lower_hex(crypto::Sha256::hash(data)) == digest.as_str();
        };
        if (!matches_digest(fragment_bytes, *files->find(html))) throw std::runtime_error("Invalid public-article HTML digest");
        std::size_t marker_count = 0;
        for (std::size_t pos = fragment.find(sfc_slot_marker); pos != std::string::npos;
             pos = fragment.find(sfc_slot_marker, pos + sfc_slot_marker.size())) ++marker_count;
        if (marker_count != slot_count) throw std::runtime_error("Unexpected public-article slot count");
        for (const auto& [name, type] : std::span{kArticleSfcSlots}.first(slot_count)) {
            const auto marker = std::format("{}{}-->", sfc_slot_marker, name);
            const auto pos = fragment.find(marker);
            if (slots->str_or(name) != type || pos == std::string::npos ||
                fragment.find(marker, pos + marker.size()) != std::string::npos) {
                throw std::runtime_error(std::format("Invalid public-article slot {}", name));
            }
        }

        std::string shell = "<!doctype html><html lang=\"en\"><head><meta charset=\"UTF-8\">"
            "<meta name=\"viewport\" content=\"width=device-width, initial-scale=1, viewport-fit=cover\">"
            "<meta name=\"color-scheme\" content=\"light dark\"><title>Fsu's Blog</title>";
        if (caps.article_read_proof) shell += "<meta name=\"fsus-article-read-proof\" content=\"enabled\">";
        if (caps.site_traffic_collect || caps.site_traffic) shell += "<meta name=\"fsus-site-traffic\" content=\"enabled\">";
        std::unordered_set<std::string_view> cacheable_styles;
        for (const auto& css : styles->as_array()) {
            const auto path = css.as_str();
            if (!sfc_asset_path(path) || !path.ends_with(".css") || !files->find(path)) {
                throw std::runtime_error("Invalid public-article stylesheet");
            }
            cacheable_styles.insert(path);
            shell += std::format("<link rel=\"stylesheet\" href=\"/{}\">", path);
        }
        auto script_path = [&](std::string_view path) {
            return sfc_asset_path(path) && path.ends_with(".js") && files->find(path);
        };
        if (const auto* enhancement = manifest->find("enhancement")) {
            const auto path = enhancement->as_str();
            if (!script_path(path)) throw std::runtime_error("Invalid public-article enhancement");
            shell += std::format("<script type=\"module\" src=\"/{}\"></script>", path);
        }
        if (const auto* deferred = manifest->find("deferred")) {
            const auto path = deferred->str_or("script");
            const auto* css = deferred->find("styles");
            if (!manifest->find("enhancement") || !script_path(path) || !css || !css->is_array()) {
                throw std::runtime_error("Invalid deferred public-article module");
            }
            shell += std::format("<meta name=\"fsus-article-deferred-script\" content=\"/{}\">", path);
            for (const auto& sheet : css->as_array()) {
                const auto href = sheet.as_str();
                if (!sfc_asset_path(href) || !href.ends_with(".css") || !files->find(href)) {
                    throw std::runtime_error("Invalid deferred public-article stylesheet");
                }
                cacheable_styles.erase(href);
                shell += std::format("<meta name=\"fsus-article-deferred-style\" content=\"/{}\">", href);
            }
        }
        shell += "</head><body class=\"fsus-root\"><!--fsus-public-content--></body></html>";
        std::vector<std::uint8_t> enhancement_source;
        std::vector<PublicArticleSfc::Style> cached_styles;
        std::vector<PublicArticleSfc::Font> cached_fonts;
        std::size_t style_bytes_remaining = kArticleSfcStyleRawBudget;
        std::size_t font_bytes_remaining = kArticleSfcFontRawBudget;
        for (const auto& [name, digest] : files->as_object()) {
            if (name == html) continue;
            if (!sfc_asset_path(name)) throw std::runtime_error(std::format("Invalid public-article file {}", name));
            auto data = read_sfc_file(caps.web_dist_dir, name, 16 * 1024 * 1024);
            if (!matches_digest(data, digest)) {
                throw std::runtime_error(std::format("Invalid public-article file {}", name));
            }
            if (name == enhancement_path && data.size() <= kArticleSfcEnhancementLimit) {
                enhancement_source = std::move(data);
            } else if (data.size() >= kMinimumPrecompressedBytes && data.size() <= style_bytes_remaining &&
                       cacheable_styles.erase(name) != 0) {
                style_bytes_remaining -= data.size();
                cached_styles.push_back({std::format("/{}", name), {std::move(data), {}}});
            } else if (data.size() >= 4 && data.capacity() <= font_bytes_remaining &&
                       sfc_hashed_woff2(name) && std::memcmp(data.data(), "wOF2", 4) == 0) {
                font_bytes_remaining -= data.capacity();
                cached_fonts.push_back({std::format("/{}", name), std::move(data)});
            }
        }
        auto enhancement = make_precompressed(std::move(enhancement_source), 6);
        if (enhancement.gzip.empty()) enhancement = {};
        for (auto& style : cached_styles) style.body.gzip = maybe_precompress_gzip(style.body.raw, 6);
        std::erase_if(cached_styles, [](const auto& style) { return style.body.gzip.empty(); });
        return std::make_shared<PublicArticleSfc>(PublicArticleSfc{
            caps.public_article_sfc_id, caps.public_article_editor_prewarm,
            slot_count >= kNeighborArticleSfcSlotCount, slot_count >= kBackdropArticleSfcSlotCount,
            std::string(version), std::move(shell), std::move(fragment),
            enhancement.gzip.empty() ? std::string{} : std::format("/{}", enhancement_path), std::move(enhancement),
            std::move(cached_styles), std::move(cached_fonts)});
    } catch (const std::exception& error) {
        std::cerr << "[fsusblog-server] Public article SFC disabled: " << error.what() << '\n';
        return {};
    }
}

struct ArticleSfcNeighbor {
    std::int32_t id;
    std::string_view title;
    bool operator==(const ArticleSfcNeighbor&) const = default;
};

using ArticleSfcNeighbors = std::array<std::optional<ArticleSfcNeighbor>, 2>;

[[nodiscard]] ArticleSfcNeighbors article_sfc_neighbors(
    std::span<const contracts::PublishedArticleRecord> articles, std::size_t index) {
    const auto neighbor = [](const contracts::PublishedArticleRecord& article) {
        return std::optional{ArticleSfcNeighbor{article.id, article.title()}};
    };
    return {
        index + 1 < articles.size() ? neighbor(articles[index + 1]) : std::nullopt,
        index > 0 ? neighbor(articles[index - 1]) : std::nullopt,
    };
}

[[nodiscard]] std::string escaped_article_sfc_neighbors(const ArticleSfcNeighbors& neighbors) {
    json::Array pairs;
    pairs.reserve(neighbors.size());
    for (const auto& neighbor : neighbors) {
        if (!neighbor) {
            pairs.emplace_back(nullptr);
            continue;
        }
        const auto title = neighbor->title;
        if (neighbor->id <= 0 || title.empty() || title.size() > wire::limits::TitleBytes ||
            !is_valid_utf8_no_nul(title)) {
            return {};
        }
        pairs.emplace_back(json::Array{json::Value(static_cast<std::int64_t>(neighbor->id)), json::Value(title)});
    }
    return xml_escape(json::stringify(json::Value(std::move(pairs))));
}

[[nodiscard]] std::string public_chrome_meta(
    const contracts::PublicSeoSettings& seo, const contracts::PublicComplianceSettings& compliance,
    bool index_shell = false) {
    json::Array brand{seo.site_logo_url, seo.site_logo_dark_url, seo.site_wordmark_url};
    if (index_shell) {
        brand.emplace_back(seo.title);
        brand.emplace_back(seo.author);
    }
    json::Value legal(nullptr);
    if (compliance.enabled) {
        const auto year = compliance.copyright_start_year
            ? json::Value(static_cast<std::int64_t>(compliance.copyright_start_year)) : json::Value(nullptr);
        json::Object fields{
            {"regionMode", compliance.region_mode},
            {"copyrightStartYear", year},
            {"copyrightOwner", compliance.copyright_owner},
            {"copyrightText", compliance.copyright_text},
            {"contentLicenseName", compliance.content_license_name},
            {"contentLicenseUrl", compliance.content_license_url},
            {"icpRecordNumber", compliance.icp_record_number},
            {"icpRecordUrl", compliance.icp_record_url},
            {"policeRecordNumber", compliance.police_record_number},
            {"policeRecordUrl", compliance.police_record_url},
            {"operatorName", compliance.operator_name},
            {"contactEmail", compliance.contact_email},
        };
        if (index_shell) fields.emplace_back("policeBadgeIconUrl", compliance.police_badge_icon_url);
        legal = std::move(fields);
    }
    auto value = json::stringify(json::Array{std::move(brand), std::move(legal)});
    const auto name = index_shell ? "fsus-public-chrome" : "fsus-article-chrome";
    auto markup = std::format("<meta name=\"{}\" content=\"{}\">", name, xml_escape(value));
    if (markup.size() > kPublicChromeMetaLimit) return {};
    return markup;
}

[[nodiscard]] std::string fill_public_article_sfc(
    const PublicArticleSfc& sfc, const contracts::PublishedArticleRecord& article,
    std::string_view published_at, std::string_view body_html, bool has_published_media,
    const ArticleSfcNeighbors& neighbors) {
    const auto title = xml_escape(article.title());
    const auto date = xml_escape(published_at.substr(0, 10));
    const auto published_at_escaped = xml_escape(published_at);
    const auto coordinate = std::format("{}:{}:{}", article.id, article.published_generation, article.revision);
    std::string taxonomy;
    if (article.category_id > 0) {
        std::format_to(std::back_inserter(taxonomy), "<a href=\"/category/{}\">{}</a>",
            article.category_id, xml_escape(article.category_name));
    }
    for (const auto& tag : article.tags) {
        std::format_to(std::back_inserter(taxonomy), "<a href=\"/tag/{}\">#{}</a>",
            tag.id, xml_escape(tag.name));
    }
    const auto neighbors_text = sfc.has_neighbor_slot ? escaped_article_sfc_neighbors(neighbors) : std::string{};
    const auto backdrop_html = (sfc.has_backdrop_slot && !article.backdrop_pack.empty())
        ? contracts::render_backdrop_svg_html(article.backdrop_pack, !article.cover_url.empty())
        : std::string{};
    const std::array<std::string_view, kArticleSfcSlots.size()> values{
        title, date, body_html, coordinate, sfc.editor_prewarm ? "1" : "0", taxonomy,
        has_published_media ? "1" : "0", neighbors_text, published_at_escaped, backdrop_html};
    std::string result;
    result.reserve(sfc.fragment.size() + body_html.size() + taxonomy.size() + neighbors_text.size() + backdrop_html.size());
    std::string_view rest(sfc.fragment);
    for (auto pos = rest.find(sfc_slot_marker); pos != std::string_view::npos; pos = rest.find(sfc_slot_marker)) {
        result += rest.substr(0, pos);
        rest.remove_prefix(pos + sfc_slot_marker.size());
        const auto end = rest.find("-->");
        const auto name = rest.substr(0, end);
        for (std::size_t i = 0; i < kArticleSfcSlots.size(); ++i) {
            if (kArticleSfcSlots[i].first == name) result += values[i];
        }
        rest.remove_prefix(end + 3);
    }
    result += rest;
    return result;
}

[[nodiscard]] std::string render_v2_shell_html(
    std::string_view prepared_template,
    bool appearance_active,
    const contracts::PublicSeoSettings& seo,
    std::string_view base_url,
    std::string_view content_html,
    std::string_view page_title,
    std::string_view description,
    std::string_view locale,
    bool is_admin,
    bool no_index,
    std::string_view public_path,
    std::string_view cover_preload = {},
    std::string_view public_chrome = {}) {
    static constexpr std::string_view kDefaultFaviconLinks =
        "<link rel=\"icon\" type=\"image/svg+xml\" href=\"/assets/favicon/favicon.svg\">"
        "<link rel=\"icon\" type=\"image/png\" sizes=\"96x96\" href=\"/assets/favicon/favicon-96x96.png\" media=\"(prefers-color-scheme: light)\">"
        "<link rel=\"icon\" type=\"image/png\" sizes=\"96x96\" href=\"/assets/favicon/favicon-dark-96x96.png\" media=\"(prefers-color-scheme: dark)\">"
        "<link rel=\"icon\" type=\"image/png\" sizes=\"64x64\" href=\"/assets/favicon/favicon-64x64.png\" media=\"(prefers-color-scheme: light)\">"
        "<link rel=\"icon\" type=\"image/png\" sizes=\"64x64\" href=\"/assets/favicon/favicon-dark-64x64.png\" media=\"(prefers-color-scheme: dark)\">"
        "<link rel=\"icon\" type=\"image/png\" sizes=\"48x48\" href=\"/assets/favicon/favicon-48x48.png\" media=\"(prefers-color-scheme: light)\">"
        "<link rel=\"icon\" type=\"image/png\" sizes=\"48x48\" href=\"/assets/favicon/favicon-dark-48x48.png\" media=\"(prefers-color-scheme: dark)\">"
        "<link rel=\"icon\" type=\"image/png\" sizes=\"32x32\" href=\"/assets/favicon/favicon-32x32.png\" media=\"(prefers-color-scheme: light)\">"
        "<link rel=\"icon\" type=\"image/png\" sizes=\"32x32\" href=\"/assets/favicon/favicon-dark-32x32.png\" media=\"(prefers-color-scheme: dark)\">"
        "<link rel=\"icon\" type=\"image/png\" sizes=\"16x16\" href=\"/assets/favicon/favicon-16x16.png\" media=\"(prefers-color-scheme: light)\">"
        "<link rel=\"icon\" type=\"image/png\" sizes=\"16x16\" href=\"/assets/favicon/favicon-dark-16x16.png\" media=\"(prefers-color-scheme: dark)\">"
        "<link rel=\"icon\" type=\"image/x-icon\" href=\"/assets/favicon/favicon.ico\" media=\"(prefers-color-scheme: light)\">"
        "<link rel=\"icon\" type=\"image/x-icon\" href=\"/assets/favicon/favicon-dark.ico\" media=\"(prefers-color-scheme: dark)\">"
        "<link rel=\"mask-icon\" href=\"/assets/favicon/safari-pinned-tab.svg\" color=\"#2A599C\">"
        "<meta name=\"msapplication-config\" content=\"/assets/favicon/browserconfig.xml\">";
    static constexpr std::string_view kDefaultAppleTouchIconLink =
        "<link rel=\"apple-touch-icon\" sizes=\"180x180\" href=\"/assets/favicon/apple-touch-icon.png\">";

    const std::string_view site_title = seo.title.empty() ? "Fsu's Blog" : std::string_view(seo.title);
    const std::string_view desc = description.empty() && !is_admin && !no_index ? std::string_view(seo.description) : description;

    auto append_head_tags = [&](std::string& out) {
        auto append_attr = [&out](std::string_view prefix, std::string_view value) {
            out.append(prefix);
            append_xml_escaped(out, value);
            out.append("\">", 2);
        };
        if (!is_admin && appearance_active) {
            out.append("<link rel=\"stylesheet\" href=\"/site-appearance/current.css\">");
        }
        if (!locale.empty()) {
            append_attr("<meta name=\"fsus-locale\" content=\"", locale);
        }
        append_attr("<meta name=\"fsus-site-title\" content=\"", site_title);
        if (!desc.empty()) {
            append_attr("<meta name=\"description\" content=\"", desc);
        }
        if (no_index) {
            out.append("<meta name=\"robots\" content=\"noindex, follow\">");
        }
        if (!is_admin && !public_path.empty() && !no_index && !base_url.empty()) {
            out.append("<link rel=\"canonical\" href=\"");
            append_xml_escaped(out, base_url);
            append_xml_escaped(out, public_path);
            out.append("\">"
                       "<link rel=\"alternate\" type=\"application/rss+xml\" title=\"RSS\" href=\"/feed/rss.xml\">"
                       "<link rel=\"alternate\" type=\"application/atom+xml\" title=\"Atom\" href=\"/feed/atom.xml\">"
                       "<link rel=\"alternate\" type=\"application/feed+json\" title=\"JSON Feed\" href=\"/feed/feed.json\">");
        }
        if (!is_admin && !no_index) {
            out.append("<link rel=\"manifest\" href=\"/manifest.webmanifest\">");
            if (!seo.author.empty()) append_attr("<meta name=\"author\" content=\"", seo.author);
            if (!seo.theme_color.empty()) append_attr("<meta name=\"theme-color\" content=\"", seo.theme_color);
            if (!seo.og_image.empty()) append_attr("<meta property=\"og:image\" content=\"", seo.og_image);
        }
        if (!seo.favicon_svg_url.empty() || !seo.favicon_ico_url.empty() || !seo.favicon_png_url.empty()) {
            if (!seo.favicon_svg_url.empty()) append_attr("<link rel=\"icon\" type=\"image/svg+xml\" href=\"", seo.favicon_svg_url);
            if (!seo.favicon_ico_url.empty()) append_attr("<link rel=\"icon\" type=\"image/x-icon\" href=\"", seo.favicon_ico_url);
            if (!seo.favicon_png_url.empty()) append_attr("<link rel=\"icon\" type=\"image/png\" href=\"", seo.favicon_png_url);
        } else {
            out.append(kDefaultFaviconLinks);
        }
        if (!seo.apple_touch_icon_url.empty()) {
            append_attr("<link rel=\"apple-touch-icon\" href=\"", seo.apple_touch_icon_url);
        } else {
            out.append(kDefaultAppleTouchIconLink);
        }
        if (!cover_preload.empty()) {
            // Desktop cover paints are image-bound. On narrow screens the text commonly wins LCP.
            out.append("<link rel=\"preload\" as=\"image\" href=\"");
            append_xml_escaped(out, cover_preload);
            out.append("\" media=\"(min-width: 40rem)\" fetchpriority=\"high\" data-fsus-article-cover-url>");
        }
        out.append(public_chrome);
    };

    static constexpr std::string_view kLangMark = "<html lang=\"en\">";
    static constexpr std::string_view kTitleMark = "<title>Fsu's Blog</title>";
    static constexpr std::string_view kHeadEndMark = "</head>";
    static constexpr std::string_view kContentMark = "<!--fsus-public-content-->";

    const std::size_t p_lang = locale.empty() ? std::string_view::npos : prepared_template.find(kLangMark);
    const std::size_t p_title = prepared_template.find(kTitleMark);
    const std::size_t p_head = prepared_template.find(kHeadEndMark);
    const std::size_t p_content = prepared_template.find(kContentMark);

    // Single-pass zero-memmove assembly for standard HTML shells (eliminates 4 full-doc moves + 15+ heap allocs!)
    const bool in_order =
        p_title != std::string_view::npos &&
        p_head != std::string_view::npos &&
        p_content != std::string_view::npos &&
        (p_lang == std::string_view::npos || p_lang + kLangMark.size() <= p_title) &&
        p_title + kTitleMark.size() <= p_head &&
        p_head + kHeadEndMark.size() <= p_content;

    if (in_order) [[likely]] {
        std::string doc;
        doc.reserve(prepared_template.size() + content_html.size() + 2048);
        std::size_t cur = 0;
        if (p_lang != std::string_view::npos) {
            doc.append(prepared_template.data() + cur, p_lang - cur);
            doc.append("<html lang=\"", 12);
            append_xml_escaped(doc, locale);
            doc.append("\">", 2);
            cur = p_lang + kLangMark.size();
        }
        doc.append(prepared_template.data() + cur, p_title - cur);
        doc.append("<title>", 7);
        if (!page_title.empty()) {
            append_xml_escaped(doc, page_title);
            doc.append(" \xc2\xb7 ", 4);
        }
        append_xml_escaped(doc, site_title);
        doc.append("</title>", 8);
        cur = p_title + kTitleMark.size();

        doc.append(prepared_template.data() + cur, p_head - cur);
        append_head_tags(doc);
        doc.append(kHeadEndMark);
        cur = p_head + kHeadEndMark.size();

        doc.append(prepared_template.data() + cur, p_content - cur);
        doc.append(content_html);
        cur = p_content + kContentMark.size();

        if (cur < prepared_template.size()) {
            doc.append(prepared_template.data() + cur, prepared_template.size() - cur);
        }
        return doc;
    }

    // Fallback for custom templates with missing or reordered markers
    std::string doc(prepared_template);
    std::string title_repl;
    title_repl.reserve(page_title.size() + site_title.size() + 32);
    title_repl.append("<title>", 7);
    if (!page_title.empty()) {
        append_xml_escaped(title_repl, page_title);
        title_repl.append(" \xc2\xb7 ", 4);
    }
    append_xml_escaped(title_repl, site_title);
    title_repl.append("</title>", 8);
    replace_first_substr(doc, kTitleMark, title_repl);
    if (!locale.empty()) {
        std::string lang_repl;
        lang_repl.reserve(locale.size() + 16);
        lang_repl.append("<html lang=\"", 12);
        append_xml_escaped(lang_repl, locale);
        lang_repl.append("\">", 2);
        replace_first_substr(doc, kLangMark, lang_repl);
    }
    std::string head;
    head.reserve(2048);
    append_head_tags(head);
    if (!head.empty()) {
        if (auto pos = doc.find(kHeadEndMark); pos != std::string::npos) {
            doc.insert(pos, head);
        }
    }
    replace_first_substr(doc, kContentMark, content_html);
    return doc;
}

[[nodiscard]] std::shared_ptr<PublishedArticleArtifact> render_article_artifact(
    std::int64_t generation,
    const contracts::PublishedArticleRecord& a,
    bool has_published_media,
    bool appearance_active,
    const contracts::PublicSeoSettings& seo,
    std::string_view base,
    std::string_view web_template,
    const std::array<std::uint8_t, 48>& fp,
    const PublicArticleSfc* sfc,
    std::optional<ArticleArtifactFormat> format = std::nullopt,
    const ArticleSfcNeighbors& neighbors = {},
    std::string_view chrome_meta = {}) {
    auto art = std::make_shared<PublishedArticleArtifact>();
    art->fingerprint = fp;
    art->has_cover = has_published_media || !a.cover_url.empty();
    art->sfc_requested = sfc != nullptr;
    if (!format || *format == ArticleArtifactFormat::Aeds) {
        art->detail_aeds = contracts::encode_article_detail_frame(generation, a);
        // Snapshot prewarming can spend more CPU to reduce transfer bytes on subsequent requests.
        art->detail_aeds_gzip = format ? maybe_precompress_gzip(art->detail_aeds)
                                      : precompress_warm_article_detail_gzip(art->detail_aeds);
    }

    if (!format || *format == ArticleArtifactFormat::Html) {
        std::string generated_body;
        std::string_view body_html = a.body_html;
        if (body_html.empty()) {
            generated_body = markdown::render_safe_html(a.body_markdown(), {.group_article_paragraphs = true});
            body_html = generated_body;
        }
        const auto published_at = format_rfc3339(a.published_at_ms);
        if (sfc && (a.body_markdown().size() > kArticleSfcMarkdownLimit || body_html.size() > kArticleSfcHtmlLimit)) {
            sfc = nullptr;
        }
        if (sfc) {
            const auto features = markdown::analyze_markdown(a.body_markdown(), false);
            if (features.has_math || features.has_mermaid || features.has_code_fence ||
                features.has_table || features.has_task_list || features.has_footnote) sfc = nullptr;
        }
        std::string_view cover_preload;
        if (sfc && !a.cover_url.empty()) {
            char cp_buf[64];
            std::memcpy(cp_buf, "/public-media/", 14);
            auto [p1, ec1] = std::to_chars(cp_buf + 14, cp_buf + sizeof(cp_buf), a.id);
            *p1++ = '/';
            auto [p2, ec2] = std::to_chars(p1, cp_buf + sizeof(cp_buf), a.published_generation);
            *p2++ = '/';
            (void)ec1; (void)ec2;
            const std::string_view cover_prefix(cp_buf, static_cast<std::size_t>(p2 - cp_buf));
            const auto cover = std::string_view(a.cover_url);
            const auto digest = cover.starts_with(cover_prefix) ? cover.substr(cover_prefix.size()) : std::string_view{};
            // Old normalization could store the hash of an empty buffer for a nonempty cover.
            constexpr std::string_view empty_sha384 = "38b060a751ac96384cd9327eb1b1e36a21fdb71114be07434c0cc7bf63f6e1da274edebfe76f65fbd51ad2f14898b95b";
            if (media_hex_digest_384(digest) && digest != empty_sha384) cover_preload = cover;
            else sfc = nullptr;
        }
        char path_buf[32];
        std::memcpy(path_buf, "/article/", 9);
        auto [path_end, path_ec] = std::to_chars(path_buf + 9, path_buf + sizeof(path_buf), a.id);
        (void)path_ec;
        const std::string_view path(path_buf, static_cast<std::size_t>(path_end - path_buf));
        std::string page_html;
        if (sfc) {
            const auto content = fill_public_article_sfc(*sfc, a, published_at, body_html, art->has_cover, neighbors);
            page_html = render_v2_shell_html(
                sfc->shell, appearance_active, seo, base, content,
                a.title(), a.summary(), "zh-CN", false, false, path, cover_preload);
            if (!chrome_meta.empty() && page_html.size() <= kArticleSfcHtmlLimit &&
                chrome_meta.size() <= kArticleSfcHtmlLimit - page_html.size()) {
                if (const auto pos = page_html.find("</head>"); pos != std::string::npos) {
                    page_html.insert(pos, chrome_meta);
                }
            }
        }
        if (page_html.empty() || page_html.size() > kArticleSfcHtmlLimit) {
            const auto backdrop_html = !a.backdrop_pack.empty()
                ? contracts::render_backdrop_svg_html(a.backdrop_pack, false)
                : std::string{};
            std::string inner_content;
            inner_content.reserve(384 + a.title().size() + body_html.size() + backdrop_html.size());
            inner_content.append(
                "<div class=\"public-initial\"><main id=\"page-content\" tabindex=\"-1\" data-fsus-public-content data-content-flow=\"content-driven\">"
                "<article class=\"reading-column editorial-page article-body\" data-fsus-surface=\"reading\">");
            inner_content.append(backdrop_html);
            inner_content.append("<h1>");
            append_xml_escaped(inner_content, a.title());
            inner_content.append("</h1><time datetime=\"");
            inner_content.append(published_at);
            inner_content.append("\">", 2);
            inner_content.append(published_at);
            inner_content.append("</time><div class=\"blog-markdown blog-markdown--article\" data-fsus-article-read-body data-fsus-article-version=\"");
            append_dec(inner_content, a.id);
            inner_content.push_back(':');
            append_dec(inner_content, a.published_generation);
            inner_content.push_back(':');
            append_dec(inner_content, a.revision);
            inner_content.append("\">", 2);
            inner_content.append(body_html);
            inner_content.append("</div></article></main></div>");
            page_html = render_v2_shell_html(
                web_template, appearance_active, seo, base, inner_content, a.title(), a.summary(), "zh-CN", false, false, path);
        }
        art->page_html = to_bytes(page_html);
        art->page_html_gzip = maybe_precompress_gzip(art->page_html);
    }
    return art;
}

[[nodiscard]] std::string make_preencoded_list_cursor(
    const std::array<std::uint8_t, 48>& key,
    std::int64_t generation,
    std::string_view scope,
    std::int32_t offset) {
    std::vector<std::uint8_t> raw;
    raw.resize(20 + scope.size());
    write_u32_le(raw.data(), wire::layouts::ArticleListCursorMagic);
    write_i32_le(raw.data() + 4, static_cast<std::int32_t>(wire::layouts::ArticleListCursorVersion));
    write_i64_le(raw.data() + 8, generation);
    write_i32_le(raw.data() + 16, offset);
    if (!scope.empty()) std::memcpy(raw.data() + 20, scope.data(), scope.size());
    auto mac = crypto::hmac_sha384(key, raw);
    raw.insert(raw.end(), mac.begin(), mac.begin() + 16);
    return base64url_encode(raw);
}

[[nodiscard]] std::shared_ptr<HotArticlesProjection> build_hot_projection_from_ptrs(
    const std::shared_ptr<const PublicSnapshot>& snap,
    std::span<const contracts::PublishedArticleRecord* const> ranked_ptrs,
    const HotArticlesProjection* prev_hot = nullptr,
    std::size_t reuse_prefix = 0,
    std::size_t worker_limit = 0) {
    auto proj = std::make_shared<HotArticlesProjection>();
    proj->generation = snap->generation;
    proj->generation_header = snap->generation_header;
    proj->bound_snapshot = snap;
    const std::size_t max_sz = std::min<std::size_t>(wire::limits::PublicArticleHotMaxSize, ranked_ptrs.size());
    proj->ranked_views.reserve(max_sz);
    for (const auto* article : ranked_ptrs.first(max_sz)) {
        proj->ranked_views.emplace_back(article->id, article->views);
    }
    const bool valid_prev = prev_hot != nullptr &&
        prev_hot->frames_by_size.size() == wire::limits::PublicArticleHotMaxSize + 1 &&
        prev_hot->etags_by_size.size() == wire::limits::PublicArticleHotMaxSize + 1;
    const std::size_t safe_reuse = valid_prev ? std::min(reuse_prefix, max_sz) : 0;
    if (valid_prev && safe_reuse == max_sz && prev_hot->ranked_views.size() == max_sz) {
        // Zero-copy refcount share: avoids copying 101 PrecompressedBlobs (202 vectors) + 101 ETags!
        proj->frames_by_size = prev_hot->frames_by_size;
        proj->etags_by_size = prev_hot->etags_by_size;
        return proj;
    }

    auto frames = std::make_shared<std::vector<SharedBlobTable::Elem>>(wire::limits::PublicArticleHotMaxSize + 1);
    auto etags = std::make_shared<std::vector<std::string>>(wire::limits::PublicArticleHotMaxSize + 1);
    auto finalize_one = [&](std::size_t sz, std::vector<std::uint8_t> frame) {
        auto dig = crypto::Sha384::hash(frame);
        std::string etag;
        etag.reserve(98);
        etag.push_back('"');
        etag.append(to_lower_hex(dig));
        etag.push_back('"');
        (*etags)[sz] = std::move(etag);
        (*frames)[sz] = std::make_shared<const PrecompressedBlob>(make_precompressed(std::move(frame)));
    };

    if (max_sz == 0) {
        finalize_one(1, contracts::encode_article_hot_frame_ptrs(snap->generation, ranked_ptrs.first(0)));
        for (std::size_t sz = 2; sz <= wire::limits::PublicArticleHotMaxSize; ++sz) {
            (*frames)[sz] = (*frames)[1];
            (*etags)[sz] = (*etags)[1];
        }
        proj->frames_by_size = SharedBlobTable(std::move(frames));
        proj->etags_by_size = SharedImmutableVec<std::string>(std::move(etags));
        return proj;
    }

    for (std::size_t sz = 1; sz <= safe_reuse; ++sz) {
        (*frames)[sz] = prev_hot->frames_by_size.at_shared(sz);
        (*etags)[sz] = prev_hot->etags_by_size[sz];
    }
    const std::size_t to_build = max_sz - safe_reuse;
    if (to_build > 0) {
        std::vector<std::vector<std::uint8_t>> raw_frames(to_build);
        contracts::encode_article_hot_frames_range(
            snap->generation, ranked_ptrs, safe_reuse + 1, max_sz, raw_frames);
        sys::run_bounded_cpu_batch(to_build, worker_limit, [&](std::size_t idx) {
            finalize_one(safe_reuse + 1 + idx, std::move(raw_frames[idx]));
        });
    }
    for (std::size_t sz = max_sz + 1; sz <= wire::limits::PublicArticleHotMaxSize; ++sz) {
        (*frames)[sz] = (*frames)[max_sz];
        (*etags)[sz] = (*etags)[max_sz];
    }
    proj->frames_by_size = SharedBlobTable(std::move(frames));
    proj->etags_by_size = SharedImmutableVec<std::string>(std::move(etags));
    return proj;
}

} // namespace

SiteCapabilities SiteCapabilities::from_environment() {
    SiteCapabilities caps;
    auto db_env = sys::getenv_opt("FSUSBLOG_DB");
    if (!db_env || db_env->empty()) {
        throw std::runtime_error("FSUSBLOG_DB is required to start fsusblog-server.");
    }
    caps.db_connection_string = *db_env;

    if (auto pub = sys::getenv_opt("FSUSBLOG_PUBLIC_ORIGIN"); pub && !pub->empty()) {
        auto po = parse_origin_strict(*pub, "FSUSBLOG_PUBLIC_ORIGIN");
        caps.public_origin = po.normalized;
        caps.public_scheme = po.scheme;
        caps.public_authority = po.authority;
        caps.baseline_seo.base_url = po.normalized;
    }

    if (auto pk = sys::getenv_opt("FSUSBLOG_PASSKEY_ORIGIN"); pk && !pk->empty()) {
        auto po = parse_origin_strict(*pk, "FSUSBLOG_PASSKEY_ORIGIN");
        caps.passkey_origin = po.normalized;
        caps.passkey_rp_id = po.host_only;
    } else if (caps.public_origin.has_value()) {
        auto po = parse_origin_strict(*caps.public_origin, "FSUSBLOG_PUBLIC_ORIGIN");
        caps.passkey_origin = po.normalized;
        caps.passkey_rp_id = po.host_only;
    }

    caps.admin_enabled = parse_env_bool("FSUSBLOG_ADMIN_ENABLED", true);

    caps.data_dir = sys::getenv_opt("FSUSBLOG_DATA_DIR").value_or("data");
    caps.private_media_root = sys::getenv_opt("FSUSBLOG_PRIVATE_MEDIA_ROOT").value_or(caps.data_dir + "/private-media");
    caps.public_media_root = sys::getenv_opt("FSUSBLOG_PUBLIC_MEDIA_ROOT").value_or(caps.data_dir + "/public-media");
    caps.site_pages_dir = sys::getenv_opt("FSUSBLOG_SITE_PAGES")
        .value_or(sys::getenv_opt("FSUSBLOG_SITE_PAGES_DIR").value_or(""));
    caps.appearance_root = sys::getenv_opt("FSUSBLOG_APPEARANCE_ROOT").value_or("");
    caps.appearance_trust_keys = sys::getenv_opt("FSUSBLOG_APPEARANCE_TRUST_KEYS").value_or("");
    caps.traffic_regions_path = sys::getenv_opt("FSUSBLOG_SITE_TRAFFIC_REGIONS").value_or("");
    caps.web_dist_dir = sys::getenv_opt("FSUSBLOG_WEB_DIST_DIR")
        .value_or(sys::getenv_opt("FSUSBLOG_WEB_DIST").value_or(""));
    if (caps.web_dist_dir.empty()) {
        for (const char* cand : {"web/dist", "../web/dist", "../../web/dist"}) {
            if (sys::stat_path(std::string(cand) + "/index.html").exists) {
                caps.web_dist_dir = cand;
                break;
            }
        }
    }
    if (caps.web_dist_dir.empty()) {
        for (const char* cand : {"web/public", "../web/public", "../../web/public"}) {
            if (sys::stat_path(std::string(cand) + "/favicon.ico").exists) {
                caps.web_dist_dir = cand;
                break;
            }
        }
    }
    if (!caps.web_dist_dir.empty()) {
        std::error_code ec;
        auto abs_dist = std::filesystem::weakly_canonical(std::filesystem::absolute(caps.web_dist_dir, ec), ec);
        if (!ec && !abs_dist.empty()) caps.web_dist_dir = abs_dist.string();
    }
    if (auto value = sys::getenv_opt("FSUSBLOG_PUBLIC_ARTICLE_SFC_ID"); value && !value->empty()) {
        std::int32_t id = 0;
        const auto [end, error] = std::from_chars(value->data(), value->data() + value->size(), id);
        if (error != std::errc{} || end != value->data() + value->size() || id < 0) {
            throw std::runtime_error("FSUSBLOG_PUBLIC_ARTICLE_SFC_ID must be zero or a positive int32 article ID.");
        }
        caps.public_article_sfc_id = id;
    }
    caps.public_article_editor_prewarm = parse_env_bool("FSUSBLOG_PUBLIC_ARTICLE_EDITOR_PREWARM", true);
    caps.node_id = sys::getenv_opt("FSUSBLOG_NODE_ID").value_or("primary-0");

    auto cpu_worker_limit = [](std::string_view name) {
        std::size_t limit = 0;
        if (auto value = sys::getenv_opt(name)) {
            auto [end, error] = std::from_chars(value->data(), value->data() + value->size(), limit);
            if (error != std::errc{} || end != value->data() + value->size() || limit > sys::kMaxBatchWorkers) {
                throw std::runtime_error(std::format("{} must be an integer from 0 to {}.", name, sys::kMaxBatchWorkers));
            }
        }
        return limit;
    };
    caps.snapshot_prewarm_workers = cpu_worker_limit("FSUSBLOG_SNAPSHOT_PREWARM_WORKERS");
    caps.snapshot_search_workers = cpu_worker_limit("FSUSBLOG_SNAPSHOT_SEARCH_WORKERS");

    caps.trust_loopback_proxy = parse_env_bool("FSUSBLOG_TRUST_LOOPBACK_PROXY", false);
    if (auto value = sys::getenv_opt("FSUSBLOG_REACTOR_AFFINITY"); value && !value->empty()) {
        if (*value == "auto" || *value == "AUTO") caps.reactor_affinity = -1;
        else if (*value == "1" || *value == "true" || *value == "TRUE" || *value == "yes") caps.reactor_affinity = 1;
        else if (*value == "0" || *value == "false" || *value == "FALSE" || *value == "no") caps.reactor_affinity = 0;
        else throw std::runtime_error("FSUSBLOG_REACTOR_AFFINITY must be auto, 0, or 1.");
    }
    if (auto value = sys::getenv_opt("FSUSBLOG_BUSY_POLL_US"); value && !value->empty()) {
        if (*value == "auto" || *value == "AUTO") {
            caps.busy_poll_us = -1;
        } else {
            int parsed = 0;
            const auto [end, error] = std::from_chars(value->data(), value->data() + value->size(), parsed);
            if (error != std::errc{} || end != value->data() + value->size() || parsed < 0 || parsed > 1'000'000) {
                throw std::runtime_error("FSUSBLOG_BUSY_POLL_US must be auto or an integer from 0 to 1000000.");
            }
            caps.busy_poll_us = parsed;
        }
    }
    if (auto value = sys::getenv_opt("FSUSBLOG_KTLS_TX"); value && !value->empty()) {
        if (*value == "auto" || *value == "AUTO") caps.ktls_tx = -1;
        else if (*value == "1" || *value == "true" || *value == "TRUE" || *value == "yes") caps.ktls_tx = 1;
        else if (*value == "0" || *value == "false" || *value == "FALSE" || *value == "no") caps.ktls_tx = 0;
        else throw std::runtime_error("FSUSBLOG_KTLS_TX must be auto, 0, or 1.");
    }
    if (auto value = sys::getenv_opt("FSUSBLOG_MSG_ZEROCOPY"); value && !value->empty()) {
        if (*value == "auto" || *value == "AUTO") caps.msg_zerocopy = -1;
        else if (*value == "1" || *value == "true" || *value == "TRUE" || *value == "yes") caps.msg_zerocopy = 1;
        else if (*value == "0" || *value == "false" || *value == "FALSE" || *value == "no") caps.msg_zerocopy = 0;
        else throw std::runtime_error("FSUSBLOG_MSG_ZEROCOPY must be auto, 0, or 1.");
    }
    caps.reader_registration = parse_env_bool("FSUSBLOG_READER_REGISTRATION", true);
    caps.site_persistent_refresh = sys::getenv_opt("FSUSBLOG_SITE_PERSISTENT_REFRESH").has_value()
        ? parse_env_bool("FSUSBLOG_SITE_PERSISTENT_REFRESH", true)
        : parse_env_bool("FSUSBLOG_SITE_REFRESH", true);
    caps.local_search_corpus = parse_env_bool("FSUSBLOG_LOCAL_SEARCH_CORPUS", true);
    caps.wide_search_corpus = parse_env_bool("FSUSBLOG_WIDE_SEARCH_CORPUS", true);
    caps.public_hot_articles = parse_env_bool("FSUSBLOG_PUBLIC_HOT_ARTICLES", true);
    caps.article_read_proof = parse_env_bool("FSUSBLOG_ARTICLE_READ_PROOF", true);
    caps.site_traffic = parse_env_bool("FSUSBLOG_SITE_TRAFFIC", true);
    caps.site_traffic_collect = parse_env_bool("FSUSBLOG_SITE_TRAFFIC_COLLECT", false);
    if (auto v = sys::getenv_opt("FSUSBLOG_SITE_TRAFFIC_RETENTION_DAYS"); v && !v->empty()) {
        auto parsed = parse_int<int>(*v, true);
        if (!parsed || *parsed < 30 || *parsed > 3650) {
            throw std::runtime_error("FSUSBLOG_SITE_TRAFFIC_RETENTION_DAYS must be an integer between 30 and 3650.");
        }
        caps.site_traffic_retention_days = *parsed;
    }
    if (auto v = sys::getenv_opt("FSUSBLOG_SITE_TRAFFIC_HOURLY_RETENTION_DAYS"); v && !v->empty()) {
        auto parsed = parse_int<int>(*v, true);
        if (!parsed || *parsed < 2 || *parsed > 90) {
            throw std::runtime_error("FSUSBLOG_SITE_TRAFFIC_HOURLY_RETENTION_DAYS must be an integer between 2 and 90.");
        }
        caps.site_traffic_hourly_retention_days = *parsed;
    }
    caps.public_comment_submissions = sys::getenv_opt("FSUSBLOG_PUBLIC_COMMENT_SUBMISSIONS").has_value()
        ? parse_env_bool("FSUSBLOG_PUBLIC_COMMENT_SUBMISSIONS", true)
        : parse_env_bool("FSUSBLOG_PUBLIC_COMMENTS", true);
    caps.signed_in_comment_replies = sys::getenv_opt("FSUSBLOG_SIGNED_IN_COMMENT_REPLIES").has_value()
        ? parse_env_bool("FSUSBLOG_SIGNED_IN_COMMENT_REPLIES", true)
        : parse_env_bool("FSUSBLOG_COMMENT_REPLIES", true);
    caps.private_inbox_writes = parse_env_bool("FSUSBLOG_PRIVATE_INBOX_WRITES", true);
    caps.document_export_tasks = parse_env_bool("FSUSBLOG_DOCUMENT_EXPORTS", true);
    caps.private_media_resumable = parse_env_bool("FSUSBLOG_PRIVATE_MEDIA_RESUMABLE", true);
    caps.appearance_activation = !caps.appearance_root.empty();

    caps.pdf_tool_root = sys::getenv_opt("FSUSBLOG_PDF_TOOL_ROOT").value_or("");
    caps.pdf_tool_sha256 = sys::getenv_opt("FSUSBLOG_PDF_TOOL_SHA256").value_or("");
    caps.platform_plugin_root = sys::getenv_opt("FSUSBLOG_PLATFORM_PLUGIN_ROOT").value_or("");
    caps.platform_plugin_linux = parse_env_bool("FSUSBLOG_PLATFORM_PLUGIN_LINUX", false);
    caps.platform_plugin_linux_sha256 = sys::getenv_opt("FSUSBLOG_PLATFORM_PLUGIN_LINUX_SHA256").value_or("");
    caps.author_plugin_preview_id = sys::getenv_opt("FSUSBLOG_AUTHOR_PLUGIN_PREVIEW_ID").value_or("");

    caps.native_v2_public_head_anchor = sys::getenv_opt("FSUSBLOG_SIGNING_HEAD_ANCHOR").value_or("");
    caps.checkpoint_archive_path = sys::getenv_opt("FSUSBLOG_CHECKPOINT_ARCHIVE_PATH").value_or("");
    caps.checkpoint_archive_sha256 = sys::getenv_opt("FSUSBLOG_CHECKPOINT_ARCHIVE_SHA256").value_or("");
    caps.checkpoint_current_anchor = sys::getenv_opt("FSUSBLOG_CHECKPOINT_CURRENT_ANCHOR").value_or("");
    caps.checkpoint_archive_enabled = !caps.checkpoint_archive_path.empty();

    if (auto sm = sys::getenv_opt("FSUSBLOG_PUBLIC_SEARCH_MODE"); sm && !sm->empty()) {
        if (*sm == "server") caps.public_search_mode = PublicSearchMode::Server;
        else if (*sm == "auto") caps.public_search_mode = PublicSearchMode::Auto;
        else if (*sm == "local") caps.public_search_mode = PublicSearchMode::Local;
        else throw std::runtime_error("FSUSBLOG_PUBLIC_SEARCH_MODE must be server, auto, or local.");
    }

    if (caps.admin_enabled) {
        caps.admin_inbox_replies = true;
        caps.admin_inbox_status = true;
        caps.admin_inbox_notice = true;
        caps.admin_inbox_shared_read = true;
        caps.admin_inbox_live = true;
        caps.admin_inbox_activity_order = true;
        caps.admin_comment_batch = true;
        caps.admin_article_rollback = true;
        caps.admin_tag_metadata = true;
        caps.admin_category_metadata = true;
        caps.site_config_editor = true;
        caps.site_page_editor = true;
    }

    caps.totp_key = read_env_key32_hex("FSUSBLOG_TOTP_KEY_HEX");
    if (auto p_hex = sys::getenv_opt("FSUSBLOG_RECOVERY_KEY_PEPPER_HEX"); p_hex && !p_hex->empty()) {
        auto bytes = from_hex(*p_hex, false);
        if (bytes && bytes->size() == 48) {
            std::array<std::uint8_t, 48> arr{};
            std::memcpy(arr.data(), bytes->data(), 48);
            caps.recovery_key_pepper = arr;
        } else if (bytes && bytes->size() == 32) {
            auto stretched = crypto::hkdf_sha384(*bytes, as_bytes("fsus:recovery-pepper:v3"), as_bytes("expand-48"), 48);
            std::array<std::uint8_t, 48> arr{};
            std::memcpy(arr.data(), stretched.data(), 48);
            sec::secure_zero(stretched);
            caps.recovery_key_pepper = arr;
        } else {
            throw std::runtime_error("FSUSBLOG_RECOVERY_KEY_PEPPER_HEX must be 96 (48 bytes) or 64 (32 bytes) hexadecimal characters.");
        }
    }
    if (auto sub_hex = sys::getenv_opt("FSUSBLOG_SUBSCRIPTION_HMAC_KEY_HEX"); sub_hex && !sub_hex->empty()) {
        auto bytes = from_hex(*sub_hex, false);
        if (!bytes || (bytes->size() != 32 && bytes->size() != 48)) {
            throw std::runtime_error("FSUSBLOG_SUBSCRIPTION_HMAC_KEY_HEX must be 64 or 96 hexadecimal characters.");
        }
        caps.subscription_hmac_key = std::move(*bytes);
    }
    caps.audit_hmac_key = read_env_key48_hex("FSUSBLOG_AUDIT_HMAC_KEY_HEX");
    if (auto mw = sys::getenv_opt("FSUSBLOG_ANON_MIX_WINDOW_MS"); mw && !mw->empty()) {
        auto parsed = parse_int<std::int32_t>(*mw);
        if (!parsed || *parsed < 0 || *parsed > 60000) {
            throw std::runtime_error("FSUSBLOG_ANON_MIX_WINDOW_MS must be an integer between 0 and 60000.");
        }
        caps.anon_mix_window_ms = *parsed;
    }
    if (auto mb = sys::getenv_opt("FSUSBLOG_ANON_MIX_MIN_BATCH"); mb && !mb->empty()) {
        auto parsed = parse_int<std::int32_t>(*mb);
        if (!parsed || *parsed < 1 || *parsed > 256) {
            throw std::runtime_error("FSUSBLOG_ANON_MIX_MIN_BATCH must be an integer between 1 and 256.");
        }
        caps.anon_mix_min_batch = *parsed;
    }
    if (auto am = sys::getenv_opt("FSUSBLOG_ARGON2_MEMORY_KIB"); am && !am->empty()) {
        auto parsed = parse_int<std::uint32_t>(*am);
        if (!parsed || *parsed < 8192 || *parsed > 1048576) {
            throw std::runtime_error("FSUSBLOG_ARGON2_MEMORY_KIB must be an integer between 8192 and 1048576.");
        }
        caps.argon2_memory_kib = *parsed;
    }
    if (auto at = sys::getenv_opt("FSUSBLOG_ARGON2_TIME_COST"); at && !at->empty()) {
        auto parsed = parse_int<std::uint32_t>(*at);
        if (!parsed || *parsed < 1 || *parsed > 32) {
            throw std::runtime_error("FSUSBLOG_ARGON2_TIME_COST must be an integer between 1 and 32.");
        }
        caps.argon2_time_cost = *parsed;
    }
    caps.pkcs11_module_path = sys::getenv_opt("FSUSBLOG_PKCS11_MODULE").value_or("");
    if (auto slot_s = sys::getenv_opt("FSUSBLOG_PKCS11_SLOT"); slot_s && !slot_s->empty()) {
        if (auto sv = parse_int<std::uint64_t>(*slot_s)) caps.pkcs11_slot = *sv;
        else throw std::runtime_error("FSUSBLOG_PKCS11_SLOT must be a non-negative integer.");
    }
    caps.pkcs11_pin_file = sys::getenv_opt("FSUSBLOG_PKCS11_PIN_FILE").value_or("");
    caps.pkcs11_key_label = sys::getenv_opt("FSUSBLOG_PKCS11_KEY_LABEL").value_or("");

    if (auto t = sys::getenv_opt("FSUSBLOG_SEO_TITLE"); t && !t->empty()) caps.baseline_seo.title = *t;
    if (auto d = sys::getenv_opt("FSUSBLOG_SEO_DESCRIPTION"); d) caps.baseline_seo.description = *d;
    if (auto a = sys::getenv_opt("FSUSBLOG_SEO_AUTHOR"); a) caps.baseline_seo.author = *a;

    if (auto ik_json = sys::getenv_opt("FSUSBLOG_INTEGRITY_KEYS_JSON"); ik_json && !ik_json->empty()) {
        auto parsed = json::parse(*ik_json);
        if (!parsed || !parsed->is_array()) {
            throw std::runtime_error("FSUSBLOG_INTEGRITY_KEYS_JSON must be a valid JSON array.");
        }
        for (const auto& item : parsed->as_array()) {
            if (!item.is_object()) continue;
            IntegrityKeyConfig kc;
            item.assign_if("keyId", kc.key_id);
            item.assign_if("publicKey", kc.public_key_b64url);
            item.assign_if("algorithm", kc.algorithm);
            item.assign_if("version", kc.version);
            item.assign_if("notBeforeUtc", kc.not_before_utc);
            item.assign_if("notAfterUtc", kc.not_after_utc);
            item.assign_if("revokedAtUtc", kc.revoked_at_utc);
            if (!kc.key_id.empty() && !kc.public_key_b64url.empty()) {
                caps.integrity_keys.push_back(std::move(kc));
            }
        }
    }
    if (auto skid = sys::getenv_opt("FSUSBLOG_SIGNING_KEY_ID"); skid && !skid->empty()) {
        caps.current_signing_key_id = *skid;
    }
    if (auto pkf = sys::getenv_opt("FSUSBLOG_SIGNING_KEY_PATH"); pkf && !pkf->empty()) {
        caps.native_v2_private_key_file = *pkf;
        caps.native_v2_signing_enabled = !caps.current_signing_key_id.empty();
    }
    if (!caps.pkcs11_module_path.empty() && (!caps.current_signing_key_id.empty() || !caps.pkcs11_key_label.empty())) {
        if (caps.current_signing_key_id.empty()) caps.current_signing_key_id = caps.pkcs11_key_label;
        caps.native_v2_signing_enabled = true;
    }

    return caps;
}

// =============================================================================
// ColdArticleCache (64-Shard Wait-Free RCU Reactor Probe + WorkPool SingleFlight)
// =============================================================================
namespace {

[[nodiscard]] std::uint32_t mix_shard_key(std::uint64_t x) noexcept {
    x ^= x >> 30;
    x *= 0xbf58476d1ce4e5b9ULL;
    x ^= x >> 27;
    x *= 0x94d049bb133111ebULL;
    x ^= x >> 31;
    return static_cast<std::uint32_t>(x);
}

} // namespace

ColdArticleCache::ColdArticleCache(std::size_t max_bytes)
    : max_bytes_per_shard_(std::max<std::size_t>(64 * 1024, max_bytes / NumShards)) {}

void ColdArticleCache::rebuild_lookup(ShardIndex& idx) {
    const std::size_t n = idx.keys.size();
    if (n == 0) {
        idx.slots.clear();
        idx.mask = 0;
        return;
    }
    std::size_t cap = 8;
    while (cap < n * 2) cap *= 2;
    idx.slots.assign(cap, 0);
    idx.mask = static_cast<std::uint32_t>(cap - 1);
    for (std::uint32_t i = 0; i < n; ++i) {
        std::uint32_t h = mix_shard_key(idx.keys[i]) & idx.mask;
        while (idx.slots[h] != 0) h = (h + 1) & idx.mask;
        idx.slots[h] = i + 1;
    }
}

const std::shared_ptr<const PublishedArticleArtifact>* ColdArticleCache::find_art(
    const ShardIndex& idx, std::uint64_t key) noexcept {
    const std::size_t n = idx.keys.size();
    if (n == 0) return nullptr;
    if (!idx.slots.empty()) {
        std::uint32_t h = mix_shard_key(key) & idx.mask;
        for (;;) {
            const std::uint32_t slot = idx.slots[h];
            if (slot == 0) return nullptr;
            const std::uint32_t i = slot - 1;
            if (i < n && idx.keys[i] == key) return &idx.arts[i];
            h = (h + 1) & idx.mask;
        }
    }
    const std::uint64_t* const keys = idx.keys.data();
    for (std::size_t i = 0; i < n; ++i) {
        if (keys[i] == key) return &idx.arts[i];
    }
    return nullptr;
}

std::size_t ColdArticleCache::artifact_bytes(const PublishedArticleArtifact& artifact) noexcept {
    return artifact.detail_aeds.size() + artifact.detail_aeds_gzip.size() +
           artifact.page_html.size() + artifact.page_html_gzip.size() + 128;
}

void ColdArticleCache::reuse_artifacts_from(
    const ColdArticleCache& previous,
    FunctionRef<bool(std::int32_t, ArticleArtifactFormat, const PublishedArticleArtifact&)> reusable) {
    // Only the snapshot builder can touch the new shards until publication.
    for (std::size_t i = 0; i < NumShards; ++i) {
        // Own only this immutable index while building, without pinning an old RCU slot.
        const auto previous_index = previous.shards_[i].read_index.load();
        if (!previous_index) continue;
        Shard& shard = shards_[i];
        try {
            std::list<LruItem> lru;
            decltype(shard.index) index;
            std::shared_ptr<ShardIndex> read_index;
            std::size_t bytes = 0;
            for (std::size_t ei = 0; ei < previous_index->keys.size(); ++ei) {
                const std::uint64_t entry_key = previous_index->keys[ei];
                const auto& entry_art = previous_index->arts[ei];
                const auto format = static_cast<ArticleArtifactFormat>(entry_key & 1u);
                if (!entry_art || entry_art->sfc_requested) continue;
                const auto& body = format == ArticleArtifactFormat::Aeds ? entry_art->detail_aeds : entry_art->page_html;
                if (body.empty()) continue;
                const std::size_t entry_bytes = artifact_bytes(*entry_art);
                if (entry_bytes > max_bytes_per_shard_ - bytes) continue;
                const auto id = std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(entry_key >> 1));
                if (!reusable(id, format, *entry_art)) continue;

                lru.push_back({entry_key, entry_bytes, entry_art});
                index.emplace(entry_key, std::prev(lru.end()));
                if (!read_index) read_index = std::make_shared<ShardIndex>();
                read_index->keys.push_back(entry_key);
                read_index->arts.push_back(entry_art);
                bytes += entry_bytes;
            }
            if (read_index) {
                rebuild_lookup(*read_index);
                shard.lru.swap(lru);
                shard.index.swap(index);
                shard.current_bytes = bytes;
                shard.read_index.store(std::move(read_index));
            }
        } catch (const std::bad_alloc&) {
            // The unpublished shard remains empty if optional cache seeding cannot allocate.
        }
    }
}

std::shared_ptr<const PublishedArticleArtifact> ColdArticleCache::try_get_nonblocking(
    std::int32_t article_id, ArticleArtifactFormat format) noexcept {
    const auto key = (static_cast<std::uint64_t>(static_cast<std::uint32_t>(article_id)) << 1) |
        static_cast<std::uint8_t>(format);
    const Shard& sh = shards_[static_cast<std::size_t>(static_cast<std::uint32_t>(article_id) * 2654435761u) & (NumShards - 1)];
    const auto guard = sh.read_index.read_guard();
    if (!guard) return nullptr;
    const ShardIndex& idx = *guard.get();
    if (const auto* art = find_art(idx, key)) return *art;
    return nullptr;
}

ColdArticleCache::Borrow ColdArticleCache::try_borrow_nonblocking(
    std::int32_t article_id, ArticleArtifactFormat format) noexcept {
    Borrow out;
    const auto key = (static_cast<std::uint64_t>(static_cast<std::uint32_t>(article_id)) << 1) |
        static_cast<std::uint8_t>(format);
    const Shard& sh = shards_[static_cast<std::size_t>(static_cast<std::uint32_t>(article_id) * 2654435761u) & (NumShards - 1)];
    auto guard = sh.read_index.read_guard();
    if (!guard) return out;
    if (const auto* art = find_art(*guard.get(), key); art && *art) {
        out.art_ = art->get();
        out.pin_ = guard.detach_pin();
    }
    return out;
}

std::shared_ptr<const PublishedArticleArtifact> ColdArticleCache::get_or_render(
    std::int32_t article_id, ArticleArtifactFormat format,
    const std::function<Artifact()>& render_fn, WaitRegistration* deferred) {
    const auto key = (static_cast<std::uint64_t>(static_cast<std::uint32_t>(article_id)) << 1) |
        static_cast<std::uint8_t>(format);
    Shard& sh = shards_[static_cast<std::size_t>(static_cast<std::uint32_t>(article_id) * 2654435761u) & (NumShards - 1)];
    std::shared_ptr<InFlight> flight;
    bool is_leader = false;
    {
        std::lock_guard lk(sh.mu);
        if (auto it = sh.index.find(key); it != sh.index.end()) {
            if (it->second != sh.lru.begin()) {
                sh.lru.splice(sh.lru.begin(), sh.lru, it->second);
            }
            return it->second->art;
        }
        auto pit = sh.pending.find(key);
        if (pit != sh.pending.end()) {
            flight = pit->second;
        } else {
            flight = std::make_shared<InFlight>();
            sh.pending.emplace(key, flight);
            is_leader = true;
        }
    }

    if (!is_leader && deferred) {
        *deferred = [flight = std::move(flight)](Waiter waiter) {
            Artifact artifact;
            std::exception_ptr error;
            {
                std::lock_guard lock(flight->mu);
                if (!flight->done) {
                    flight->waiters.push_back(std::move(waiter));
                    return;
                }
                artifact = flight->art;
                error = flight->err;
            }
            waiter(std::move(artifact), error);
        };
        return nullptr;
    }
    if (!is_leader) {
        std::unique_lock flk(flight->mu);
        flight->cv.wait(flk, [&]() { return flight->done; });
        if (flight->err) std::rethrow_exception(flight->err);
        return flight->art;
    }

    std::shared_ptr<const PublishedArticleArtifact> produced;
    std::exception_ptr captured;
    {
        render_sem_.acquire();
        struct SemGuard {
            std::counting_semaphore<4>& s;
            ~SemGuard() { s.release(); }
        } guard{render_sem_};
        try {
            produced = render_fn();
        } catch (...) {
            captured = std::current_exception();
        }
    }

    // Destroy evicted response buffers and retired RCU shard snapshots outside the shard lock, after waking followers.
    std::list<LruItem> evicted;
    std::vector<std::shared_ptr<const ShardIndex>> retired_indices;
    {
        std::lock_guard lk(sh.mu);
        if (produced) {
            const std::size_t item_bytes = artifact_bytes(*produced);
            if (item_bytes <= max_bytes_per_shard_) {
                try {
                    // Allocate both nodes before evicting anything or changing byte accounting.
                    sh.lru.push_front(LruItem{key, item_bytes, produced});
                    try {
                        sh.index.emplace(key, sh.lru.begin());
                    } catch (...) {
                        sh.lru.pop_front();
                        throw;
                    }
                    while (sh.current_bytes > max_bytes_per_shard_ - item_bytes) {
                        const auto& victim = sh.lru.back();
                        sh.current_bytes -= victim.bytes;
                        sh.index.erase(victim.key);
                        evicted.splice(evicted.end(), sh.lru, std::prev(sh.lru.end()));
                    }
                    sh.current_bytes += item_bytes;
                    // Publish wait-free RCU SoA snapshot of shard entries in MRU order for zero-lock reactor probes.
                    auto next_idx = std::make_shared<ShardIndex>();
                    next_idx->keys.reserve(sh.lru.size());
                    next_idx->arts.reserve(sh.lru.size());
                    for (const auto& item : sh.lru) {
                        next_idx->keys.push_back(item.key);
                        next_idx->arts.push_back(item.art);
                    }
                    rebuild_lookup(*next_idx);
                    sh.read_index.store(std::move(next_idx), [&](std::shared_ptr<const ShardIndex> old) noexcept {
                        try { retired_indices.push_back(std::move(old)); } catch (...) {}
                    });
                } catch (const std::bad_alloc&) {
                    // A successful render is still usable if the optional cache cannot store it.
                }
            }
        }
        sh.pending.erase(key);
    }

    std::vector<Waiter> waiters;
    {
        std::lock_guard flk(flight->mu);
        waiters.swap(flight->waiters);
        flight->art = produced;
        flight->err = captured;
        flight->done = true;
    }
    flight->cv.notify_all();
    // Completion can run immediately; never call into HTTP while holding a cache lock or render permit.
    for (auto& waiter : waiters) {
        try { waiter(produced, captured); } catch (...) {}
    }
    if (captured) std::rethrow_exception(captured);
    return produced;
}

// =============================================================================
// RelatedReadingLru (64-Shard 4-Way Wait-Free Striped RCU Cache)
// =============================================================================
void RelatedReadingLru::release_table_buckets(const Table* table) noexcept {
    if (!table) return;
    for (Bucket* bucket : table->ptrs) {
        if (bucket && --bucket->table_refs == 0) delete bucket;
    }
}

RelatedReadingLru::~RelatedReadingLru() {
    table_rcu_.reset_all([](std::shared_ptr<const Table> retired) noexcept {
        release_table_buckets(retired.get());
    });
    canonical_.reset();
}

std::shared_ptr<const PrecompressedBlob> RelatedReadingLru::get_blob(std::int32_t article_id) const noexcept {
    return try_get_blob_nonblocking(article_id);
}

std::shared_ptr<const PrecompressedBlob> RelatedReadingLru::try_get_blob_nonblocking(std::int32_t article_id) const noexcept {
    auto g = table_rcu_.read_guard();
    if (!g) return nullptr;
    const Bucket* bucket = g.get()->ptrs[shard_index(article_id)];
    if (!bucket) return nullptr;
    for (const auto& e : bucket->ways) {
        if (e.article_id == article_id && e.blob) return e.blob;
    }
    return nullptr;
}

RelatedReadingLru::Borrow RelatedReadingLru::try_borrow_nonblocking(std::int32_t article_id) const noexcept {
    Borrow out;
    out.guard_ = table_rcu_.read_guard();
    if (!out.guard_) return out;
    const Bucket* bucket = out.guard_.get()->ptrs[shard_index(article_id)];
    if (!bucket) return out;
    for (const auto& e : bucket->ways) {
        if (e.article_id == article_id && e.blob) {
            out.blob_ = e.blob.get();
            return out;
        }
    }
    return out;
}

void RelatedReadingLru::put_blob(std::int32_t article_id, std::shared_ptr<const PrecompressedBlob> blob) {
    if (!blob) return;
    std::lock_guard lk(writer_mu_);
    auto next = std::make_shared<Table>();
    if (canonical_) next->ptrs = canonical_->ptrs;
    const auto shard = shard_index(article_id);
    auto* bucket = next->ptrs[shard] ? new Bucket(*next->ptrs[shard]) : new Bucket();
    std::size_t pos = Ways - 1;
    for (std::size_t i = 0; i < Ways; ++i) {
        if (bucket->ways[i].article_id == article_id || !bucket->ways[i].blob) {
            pos = i;
            break;
        }
    }
    for (std::size_t i = pos; i > 0; --i) {
        bucket->ways[i] = std::move(bucket->ways[i - 1]);
    }
    bucket->ways[0] = Entry{article_id, std::move(blob)};
    bucket->table_refs = 1;
    next->ptrs[shard] = bucket;
    if (canonical_) {
        for (std::size_t i = 0; i < NumShards; ++i) {
            if (i != shard && next->ptrs[i]) ++next->ptrs[i]->table_refs;
        }
    }
    canonical_ = next;
    table_rcu_.store(std::move(next), [](std::shared_ptr<const Table> retired) noexcept {
        release_table_buckets(retired.get());
    });
}

std::shared_ptr<const std::vector<std::uint8_t>> RelatedReadingLru::get(std::int32_t article_id) const noexcept {
    auto blob = get_blob(article_id);
    if (!blob) return nullptr;
    return std::shared_ptr<const std::vector<std::uint8_t>>(blob, &blob->raw);
}

std::shared_ptr<const std::vector<std::uint8_t>> RelatedReadingLru::try_get_nonblocking(
    std::int32_t article_id,
    std::shared_ptr<const std::vector<std::uint8_t>>* out_gzip) const noexcept {
    auto blob = try_get_blob_nonblocking(article_id);
    if (!blob) return nullptr;
    if (out_gzip) {
        *out_gzip = blob->gzip.empty()
            ? nullptr
            : std::shared_ptr<const std::vector<std::uint8_t>>(blob, &blob->gzip);
    }
    return std::shared_ptr<const std::vector<std::uint8_t>>(blob, &blob->raw);
}

void RelatedReadingLru::put(std::int32_t article_id, std::shared_ptr<const std::vector<std::uint8_t>> frame) {
    put_with_gzip(article_id, std::move(frame), nullptr);
}

void RelatedReadingLru::put_with_gzip(
    std::int32_t article_id,
    std::shared_ptr<const std::vector<std::uint8_t>> frame,
    std::shared_ptr<const std::vector<std::uint8_t>> gzip_frame) {
    if (!frame) return;
    auto blob = std::make_shared<PrecompressedBlob>();
    blob->raw = *frame;
    if (gzip_frame) blob->gzip = *gzip_frame;
    put_blob(article_id, std::move(blob));
}

std::shared_ptr<const PublishedArticleArtifact> PublicSnapshot::try_resolve_article_artifact_nonblocking(
    std::int32_t article_id, ArticleArtifactFormat format) const noexcept {
    if (auto it = prewarmed_articles.find(article_id); it != prewarmed_articles.end()) {
        return it->second;
    }
    if (cold_article_cache) {
        return cold_article_cache->try_get_nonblocking(article_id, format);
    }
    return nullptr;
}

std::shared_ptr<const PublishedArticleArtifact> PublicSnapshot::resolve_article_artifact(
    std::int32_t article_id, ArticleArtifactFormat format, ColdArticleCache::WaitRegistration* deferred) const {
    if (auto it = prewarmed_articles.find(article_id); it != prewarmed_articles.end()) {
        return it->second;
    }
    auto idx_it = article_index_by_id.find(article_id);
    if (idx_it == article_index_by_id.end()) return nullptr;
    const auto& art_rec = articles[idx_it->second];

    auto do_render = [&]() -> std::shared_ptr<const PublishedArticleArtifact> {
        const std::string_view base = base_url.empty() ? "http://localhost" : std::string_view(base_url);
        // Cold entries use the ordinary renderer. SFC HTML is prepared before snapshot publication.
        // The fingerprint is only used when carrying prewarmed artifacts across generations.
        return render_article_artifact(
            generation, art_rec, articles_with_published_media.contains(article_id),
            appearance_active, seo, base, web_template_html, {}, nullptr, format);
    };

    if (cold_article_cache) {
        return cold_article_cache->get_or_render(article_id, format, do_render, deferred);
    }
    return do_render();
}

void Publications::map_sfc_startup_assets(http::Router& router) const {
    if (!article_sfc_) return;
    const auto add_asset = [&](std::string_view path, const PrecompressedBlob& body, std::string_view content_type) {
        router.add_static_get(path, [sfc_rcu = &article_sfc_rcu_, blob = &body, content_type](const http::Request& request) {
            const bool gzip = request.accepts_gzip();
            http::Response response;
            response.shared_body = gzip ? blob->gzip : blob->raw;
            auto g = sfc_rcu->read_guard();
            response.rcu_pin = g.detach_pin();
            response.set_content_type(content_type);
            response.set_header("Cache-Control", "public, max-age=31536000, immutable");
            response.set_header("Vary", "Accept-Encoding");
            if (gzip) response.set_header("Content-Encoding", "gzip");
            return response;
        });
    };
    if (!article_sfc_->enhancement_url.empty()) {
        add_asset(article_sfc_->enhancement_url, article_sfc_->enhancement, "text/javascript; charset=utf-8");
    }
    for (const auto& style : article_sfc_->styles) add_asset(style.url, style.body, "text/css; charset=utf-8");
    for (const auto& font : article_sfc_->fonts) {
        router.add_static_get(font.url, [sfc_rcu = &article_sfc_rcu_, lease = &lease_, bytes = std::span{font.body}](const http::Request&) {
            http::Response response;
            response.shared_body = bytes;
            auto g = sfc_rcu->read_guard();
            response.rcu_pin = g.detach_pin();
            response.set_content_type("font/woff2");
            response.set_header("Cache-Control", "public, max-age=31536000, immutable");
            if (!lease->is_current()) [[unlikely]] {
                auto err = http::Response::text("This operation is temporarily unavailable.", 503);
                err.set_no_store();
                err.set_header("Retry-After", "1");
                return err;
            }
            return response;
        });
    }
}

Publications::Publications(const SiteCapabilities& caps, pg::InstanceLease& lease)
    : caps_(caps), article_sfc_(load_public_article_sfc(caps)), lease_(lease) {
    if (article_sfc_) article_sfc_rcu_.store(article_sfc_);
    reaper_thread_ = std::jthread([this]() {
        sys::set_thread_worker_priority();
        while (true) {
            // Reclaim any quiescent retired WaitFreeStripedRcu slots and route displaced owners to retired_objects_
            if (snap_rcu_.has_retired()) {
                snap_rcu_.try_reclaim_retired([this](std::shared_ptr<const PublicSnapshot> old) noexcept {
                    retire_off_reactor(std::move(old));
                });
            }
            if (hot_rcu_.has_retired()) {
                hot_rcu_.try_reclaim_retired([this](std::shared_ptr<const HotArticlesProjection> old) noexcept {
                    retire_off_reactor(std::move(old));
                });
            }

            std::vector<std::shared_ptr<const void>> to_destroy;
            bool stopping = false;
            {
                std::unique_lock lk(retired_mu_);
                auto drain_ready_locked = [&]() {
                    if (reaper_stop_) {
                        to_destroy.swap(retired_objects_);
                        return;
                    }
                    if (!retired_objects_.empty()) {
                        // Move sole owners into the destructor batch before compacting.
                        // Every overwritten or erased slot is moved-from, so no object
                        // is destroyed while holding retired_mu_. A pinned-only poll
                        // neither allocates nor moves the retained owners.
                        auto keep = retired_objects_.begin();
                        for (auto it = retired_objects_.begin(); it != retired_objects_.end(); ++it) {
                            if (it->use_count() <= 1) {
                                to_destroy.push_back(std::move(*it));
                            } else {
                                if (keep != it) *keep = std::move(*it);
                                ++keep;
                            }
                        }
                        const bool removed = keep != retired_objects_.end();
                        retired_objects_.erase(keep, retired_objects_.end());
                        if (retired_objects_.empty()) {
                            // Do not retain a burst-sized queue allocation when idle.
                            std::vector<std::shared_ptr<const void>>{}.swap(retired_objects_);
                        } else if (removed && retired_objects_.capacity() / 4 > retired_objects_.size()) {
                            // Recover burst storage while a small set of owners remains pinned.
                            // This is opportunistic: allocation failure must not stop the reaper.
                            try { retired_objects_.shrink_to_fit(); } catch (const std::bad_alloc&) {}
                        }
                    }
                };

                drain_ready_locked();
                stopping = reaper_stop_;
                if (!stopping && to_destroy.empty()) {
                    const bool has_pending = !retired_objects_.empty() ||
                                             snap_rcu_.has_retired() ||
                                             hot_rcu_.has_retired();
                    if (!has_pending) {
                        // Completely idle: zero periodic CPU wakeups until next retirement or shutdown!
                        retired_cv_.wait(lk, [this]() {
                            return reaper_stop_ || !retired_objects_.empty() ||
                                   snap_rcu_.has_retired() || hot_rcu_.has_retired();
                        });
                    } else {
                        // Active readers still holding retired snapshots/RCU slots: short bounded poll.
                        retired_cv_.wait_for(lk, std::chrono::milliseconds(10), [this]() {
                            return reaper_stop_;
                        });
                    }
                    drain_ready_locked();
                    stopping = reaper_stop_;
                }
            }
            // Free unowned snapshots on this thread, outside the queue mutex.
            to_destroy.clear();
            if (stopping) break;
        }
    });
}

Publications::~Publications() {
    // All callers using the publisher must already be stopped. Owned snapshots
    // returned via shared_ptr do not have to be released before destruction.
    snap_rcu_.reset_all([this](std::shared_ptr<const PublicSnapshot> old) noexcept {
        retire_off_reactor(std::move(old));
    });
    hot_rcu_.reset_all([this](std::shared_ptr<const HotArticlesProjection> old) noexcept {
        retire_off_reactor(std::move(old));
    });
    {
        std::lock_guard lk(retired_mu_);
        reaper_stop_ = true;
    }
    retired_cv_.notify_all();
    if (reaper_thread_.joinable()) reaper_thread_.join();
}

void Publications::retire_off_reactor(std::shared_ptr<const void> obj) noexcept {
    if (!obj) return;
    try {
        {
            std::lock_guard lk(retired_mu_);
            retired_objects_.push_back(std::move(obj));
        }
        retired_cv_.notify_one();
    } catch (...) {}
}

std::shared_ptr<const PublicSnapshot> Publications::build_requested_snapshot(
    pg::PgPool& pool, std::unique_lock<std::mutex>& lk) {
    build_in_flight_ = true;
    const auto building_for = requested_epoch_.load(std::memory_order_acquire);
    const auto hint = pending_hint_;
    const auto mutation = std::exchange(pending_mutation_, std::nullopt);
    pending_hint_ = RefreshHint::IdlePoll;
    lk.unlock();

    std::shared_ptr<const PublicSnapshot> result;
    std::exception_ptr error;
    try {
        result = rebuild_from_db(pool, pg::DbClass::PublicRead, hint, mutation);
    } catch (...) {
        error = std::current_exception();
    }

    lk.lock();
    build_in_flight_ = false;
    if (!error) built_epoch_.store(building_for, std::memory_order_release);
    coord_cv_.notify_all();
    if (error) std::rethrow_exception(error);
    return result;
}

std::shared_ptr<const PublicSnapshot> Publications::refresh_coalesced(
    pg::PgPool& pool, RefreshHint hint, std::optional<ArticleMutation> mutation) {
    const auto target = requested_epoch_.fetch_add(1, std::memory_order_acq_rel) + 1;
    std::unique_lock lk(coord_mu_);
    pending_mutation_ = pending_hint_ == RefreshHint::IdlePoll ? mutation : std::nullopt;
    if (pending_hint_ == RefreshHint::IdlePoll) {
        pending_hint_ = hint;
    } else if (pending_hint_ == RefreshHint::MonotonicPublish && hint == RefreshHint::DirtyMutation) {
        pending_hint_ = RefreshHint::DirtyMutation;
    }
    while (built_epoch_.load(std::memory_order_acquire) < target) {
        if (build_in_flight_) {
            coord_cv_.wait(lk, [&] {
                return !build_in_flight_ || built_epoch_.load(std::memory_order_acquire) >= target;
            });
        } else {
            return build_requested_snapshot(pool, lk);
        }
    }
    return current();
}

void Publications::request_background_refresh() {
    {
        std::lock_guard lk(coord_mu_);
        background_requested_epoch_ = requested_epoch_.fetch_add(1, std::memory_order_acq_rel) + 1;
    }
    coord_cv_.notify_all();
}

void Publications::run_background_refresh(pg::PgPool& pool, std::stop_token stop) {
    sys::set_thread_worker_priority();
    std::unique_lock lk(coord_mu_);
    auto has_pending_build = [&] {
        return !build_in_flight_ && built_epoch_.load(std::memory_order_acquire) < background_requested_epoch_;
    };
    while (coord_cv_.wait(lk, stop, has_pending_build) && !stop.stop_requested()) {
        try {
            (void)build_requested_snapshot(pool, lk);
        } catch (...) {
            // Keep the epoch pending; retry without a busy loop or blocking other maintenance.
            coord_cv_.wait_for(lk, stop, std::chrono::seconds(1), [&] {
                return built_epoch_.load(std::memory_order_acquire) >= background_requested_epoch_;
            });
        }
    }
}

Publications::SchemaTableFlags Publications::ensure_table_flags(pg::PgConnection& db) const {
    auto unpack = [](std::uint32_t bits) noexcept -> SchemaTableFlags {
        SchemaTableFlags f{};
        f.initialized = (bits & (1u << 0)) != 0;
        f.taxonomy_epoch = (bits & (1u << 1)) != 0;
        f.site_config_override = (bits & (1u << 2)) != 0;
        f.site_page_content = (bits & (1u << 3)) != 0;
        f.article_read_total = (bits & (1u << 4)) != 0;
        f.article_publication_media = (bits & (1u << 5)) != 0;
        f.article_publication_cover = (bits & (1u << 6)) != 0;
        f.article_publication_backdrop = (bits & (1u << 7)) != 0;
        return f;
    };
    const std::uint32_t cached = table_flags_bits_.load(std::memory_order_acquire);
    if ((cached & 1u) != 0) return unpack(cached);

    std::uint32_t bits = (1u << 0);
    static const std::array<std::string, 7> kProbeNames = {
        "taxonomy_epoch",
        "site_config_override",
        "site_page_content",
        "article_read_total",
        "article_publication_media",
        "article_publication_cover",
        "article_publication_backdrop",
    };
    (void)db.query_each_args("SELECT c.relname "
        "FROM pg_catalog.pg_class c "
        "JOIN pg_catalog.pg_namespace n ON n.oid = c.relnamespace "
        "WHERE n.nspname = 'public' AND c.relkind = 'r' AND c.relname = ANY($1::text[])", [&bits](const pg::PgRowView& rv) {
            auto name = rv.as_str_view(0);
            if (name == "taxonomy_epoch") bits |= (1u << 1);
            else if (name == "site_config_override") bits |= (1u << 2);
            else if (name == "site_page_content") bits |= (1u << 3);
            else if (name == "article_read_total") bits |= (1u << 4);
            else if (name == "article_publication_media") bits |= (1u << 5);
            else if (name == "article_publication_cover") bits |= (1u << 6);
            else if (name == "article_publication_backdrop") bits |= (1u << 7);
        },
        kProbeNames);
    table_flags_bits_.store(bits, std::memory_order_release);
    return unpack(bits);
}

void Publications::store_hot_unlocked(std::shared_ptr<const HotArticlesProjection> next) noexcept {
    hot_rcu_.store(std::move(next), [this](std::shared_ptr<const HotArticlesProjection> old) noexcept {
        retire_off_reactor(std::move(old));
    });
    if (hot_rcu_.has_retired()) {
        std::lock_guard lk(retired_mu_);
        retired_cv_.notify_one();
    }
}

void Publications::store_snapshot(std::shared_ptr<const PublicSnapshot> next,
                                  std::shared_ptr<const HotArticlesProjection> initial_hot) noexcept {
    std::lock_guard lk(publication_swap_mu_);
    snap_rcu_.store(std::move(next), [this](std::shared_ptr<const PublicSnapshot> old) noexcept {
        retire_off_reactor(std::move(old));
    });
    if (snap_rcu_.has_retired()) {
        std::lock_guard rlk(retired_mu_);
        retired_cv_.notify_one();
    }
    if (initial_hot) store_hot_unlocked(std::move(initial_hot));
}

bool Publications::store_hot_if_current(std::shared_ptr<const HotArticlesProjection> next) noexcept {
    if (!next) return false;
    const auto bound = next->bound_snapshot.lock();
    if (!bound) return false;
    std::lock_guard lk(publication_swap_mu_);
    if (!is_current_raw(bound.get())) return false;
    store_hot_unlocked(std::move(next));
    return true;
}

void Publications::refresh_hot_articles_from_db(pg::PgPool& pool, pg::DbClass db_class) {
    auto snap = current();
    if (!snap || !lease_.is_current()) return;

    try {
        std::vector<std::pair<std::int32_t, std::int32_t>> views;
        views.reserve(wire::limits::PublicArticleHotMaxSize);
        {
            auto conn = pool.acquire(db_class);
            if (!ensure_table_flags(conn.get()).article_read_total) return;
            const std::array p = {pg::PgParam::i32(static_cast<std::int32_t>(wire::limits::PublicArticleHotMaxSize))};
            (void)conn->query_each(
                "WITH active AS NOT MATERIALIZED ("
                "  SELECT a.id FROM public.article_publication ap JOIN public.article a ON a.id = ap.article_id WHERE NOT a.deleted"
                ") "
                "SELECT art.article_id, art.views FROM public.article_read_total art "
                "JOIN active act ON act.id = art.article_id "
                "ORDER BY art.views DESC, art.article_id DESC LIMIT $1",
                p, [&](const pg::PgRowView& row) { views.emplace_back(row.as_i32(0), row.as_i32(1)); });
        }

        if (!is_current_raw(snap.get()) || !lease_.is_current()) return;
        // The same snapshot supplies immutable titles for the ranked IDs.
        const auto current = current_hot();
        const bool same_snapshot = current && !current->frames_by_size.empty() &&
            current->bound_snapshot.lock().get() == snap.get();
        if (same_snapshot && views.size() == wire::limits::PublicArticleHotMaxSize &&
            current->ranked_views == views) {
            return;
        }
        std::vector<contracts::PublishedArticleRecord> overlay;
        overlay.reserve(wire::limits::PublicArticleHotMaxSize);
        std::unordered_set<std::int32_t> seen;
        seen.reserve(wire::limits::PublicArticleHotMaxSize * 2);
        auto append = [&](const contracts::PublishedArticleRecord& a, std::int32_t count) {
            contracts::PublishedArticleRecord copy;
            copy.id = a.id;
            copy.views = count;
            copy.revision_text = a.revision_text;
            overlay.push_back(std::move(copy));
        };
        for (const auto& [id, count] : views) {
            if (auto it = snap->article_index_by_id.find(id); it != snap->article_index_by_id.end()) {
                seen.insert(id);
                append(snap->articles[it->second], count);
            }
        }
        for (std::uint32_t idx : snap->popular_article_order) {
            if (overlay.size() >= wire::limits::PublicArticleHotMaxSize) break;
            const auto& a = snap->articles[idx];
            if (seen.insert(a.id).second) append(a, a.views);
        }
        if (same_snapshot &&
            std::ranges::equal(current->ranked_views, overlay, {}, {}, [](const auto& article) {
                return std::pair{article.id, article.views};
            })) {
            return;
        }
        std::size_t same_prefix = 0;
        if (same_snapshot) {
            const std::size_t cmp_n = std::min(current->ranked_views.size(), overlay.size());
            while (same_prefix < cmp_n &&
                   current->ranked_views[same_prefix].first == overlay[same_prefix].id &&
                   current->ranked_views[same_prefix].second == overlay[same_prefix].views) {
                ++same_prefix;
            }
        }
        std::vector<const contracts::PublishedArticleRecord*> ranked;
        ranked.reserve(overlay.size());
        for (const auto& rec : overlay) ranked.push_back(&rec);
        auto hot = build_hot_projection_from_ptrs(
            snap, ranked, same_snapshot ? current.get() : nullptr, same_prefix, caps_.snapshot_prewarm_workers);
        if (lease_.is_current()) (void)store_hot_if_current(std::move(hot));
    } catch (...) {}
}

struct Publications::SnapshotBuildInput {
    struct RawCatRow { std::int32_t id; std::string name; std::string desc; };
    struct RawTagRow { std::int32_t id; std::string name; std::string desc; };
    struct RawMediaRow {
        std::array<std::uint8_t, 48> digest;
        std::int32_t ordinal, format, length, width, height;
    };
    FlatIntMap<std::int32_t, std::vector<RawMediaRow>> media_by_article;

    std::shared_ptr<PublicSnapshot> snapshot;
    std::vector<std::pair<std::size_t, std::size_t>> reused_revisions;
    std::vector<std::pair<std::size_t, std::shared_ptr<contracts::PublishedRevisionText>>> pending_summaries;
    std::unordered_map<std::string, std::pair<std::int64_t, std::string>> db_pages;
    std::vector<std::uint64_t> tag_edges;
    bool unchanged_mvcc_hit = false;
    bool reuse_retained_tags = false;
    bool reuse_retained_categories = false;
    std::vector<RawCatRow> raw_cats;
    std::vector<RawTagRow> raw_tags;
};

const std::string& Publications::load_web_template_html_cached() {
    if (caps_.web_dist_dir.empty()) {
        if (!template_cache_valid_) {
            template_cache_html_ = load_web_template_html(caps_);
            template_cache_exists_ = false;
            template_cache_size_ = 0;
            template_cache_mtime_ms_ = 0;
            template_cache_inode_ = 0;
            template_cache_valid_ = true;
        }
        return template_cache_html_;
    }
    const std::string idx_path = caps_.web_dist_dir + "/index.html";
    const auto st = sys::stat_path(idx_path);
    const bool reg = st.exists && st.is_regular;
    if (template_cache_valid_ &&
        template_cache_exists_ == reg &&
        (!reg || (template_cache_size_ == st.size &&
                  template_cache_mtime_ms_ == st.mtime_unix_ms &&
                  template_cache_inode_ == st.inode))) {
        return template_cache_html_;
    }
    template_cache_html_ = load_web_template_html(caps_);
    template_cache_exists_ = reg;
    template_cache_size_ = reg ? st.size : 0;
    template_cache_mtime_ms_ = reg ? st.mtime_unix_ms : 0;
    template_cache_inode_ = reg ? st.inode : 0;
    template_cache_valid_ = true;
    return template_cache_html_;
}

std::shared_ptr<const PublicSnapshot> Publications::rebuild_from_db(
    pg::PgPool& pool, pg::DbClass db_class, RefreshHint hint, std::optional<ArticleMutation> mutation) {
    std::lock_guard rebuild_lk(rebuild_mu_);
    lease_.require_current();
    auto previous = current();
    auto input = [&] {
        auto conn = pool.acquire(db_class);
        return load_snapshot_inputs(conn.get(), previous.get(), hint, /*allow_optimistic_commit=*/true, mutation);
    }(); // Return the committed read connection before candidate assembly.
    return assemble_snapshot(std::move(input), std::move(previous));
}

namespace {
std::array<std::uint64_t, 12> compute_site_pages_dir_sig(std::string_view dir) noexcept {
    std::array<std::uint64_t, 12> sig{};
    if (dir.empty()) return sig;
    static constexpr std::array<std::string_view, 4> kSlugs = {"about", "privacy", "guidelines", "copyright"};
    std::string path;
    path.reserve(dir.size() + 16);
    for (std::size_t i = 0; i < kSlugs.size(); ++i) {
        path.assign(dir);
        path.push_back('/');
        path.append(kSlugs[i]);
        path.append(".md");
        const auto st = sys::stat_path(path);
        if (st.exists && st.is_regular) {
            sig[i * 3 + 0] = static_cast<std::uint64_t>(st.size) | (1ULL << 63);
            sig[i * 3 + 1] = static_cast<std::uint64_t>(st.mtime_unix_ms);
            sig[i * 3 + 2] = static_cast<std::uint64_t>(st.inode);
        }
    }
    return sig;
}
} // namespace

Publications::SnapshotBuildInput Publications::load_snapshot_inputs(
    pg::PgConnection& db, const PublicSnapshot* previous, RefreshHint hint, bool allow_optimistic_commit,
    std::optional<ArticleMutation> mutation) {
    SnapshotBuildInput input;
    const auto flags = ensure_table_flags(db);
    const auto dir_sig = compute_site_pages_dir_sig(caps_.site_pages_dir);
    // Zero-DDL PostgreSQL 18 MVCC short-circuit inside a 1-RTT REPEATABLE READ READ ONLY transaction:
    // reads singleton public.taxonomy_epoch so ACCESS EXCLUSIVE table locks block inside the read tx
    // and honor cancellation, while idle clusters skip all 12+ manifest/fingerprint queries (~80 us).
    // Skip the probe when triggered right after a local mutation (xmax is guaranteed to have moved).
    if (hint == RefreshHint::IdlePoll &&
        previous && !previous->pg_xip_snapshot.empty() && !previous->articles.empty() &&
        previous->article_sfc == article_sfc_ &&
        previous->appearance_active == caps_.appearance_activation &&
        previous->site_pages_dir_sig == dir_sig &&
        load_web_template_html_cached() == previous->web_template_html) {
        std::string cur_xip;
        const std::string_view probe_sql = flags.taxonomy_epoch
            ? "SELECT pg_catalog.pg_current_snapshot()::text, COALESCE(MAX(revision), 0) FROM public.taxonomy_epoch"
            : "SELECT pg_catalog.pg_current_snapshot()::text";
        const std::array<pg::PgPipelineItem, 3> probe_pipe = {{
            {"BEGIN ISOLATION LEVEL REPEATABLE READ READ ONLY", {}, {}, true},
            {probe_sql, {}, [&](const pg::PgRowView& rv) {
                if (rv.size() > 0 && !rv.is_null(0)) cur_xip = rv.as_str(0);
            }, false},
            {"COMMIT", {}, {}, true},
        }};
        try {
            db.execute_pipeline_discard(probe_pipe);
        } catch (...) {
            if (db.in_transaction()) {
                pg::PgTransaction cleanup(db, pg::PgTransaction::AlreadyBegun{});
            }
            throw;
        }
        if (!cur_xip.empty() && cur_xip == previous->pg_xip_snapshot) {
            input.unchanged_mvcc_hit = true;
            return input;
        }
    }
    auto& snap = input.snapshot;
    snap = std::make_shared<PublicSnapshot>();
    snap->site_pages_dir_sig = dir_sig;
    snap->seo = caps_.baseline_seo;
    snap->compliance = caps_.baseline_compliance;
    auto& db_pages = input.db_pages;
    const bool has_views_tbl = flags.article_read_total;
    const bool has_pub_media = flags.article_publication_media;
    const bool has_pub_cover = flags.article_publication_cover && has_pub_media;

    {
        std::int64_t tax_ep_rev = 0;
        std::int64_t cfg_rev = 0;
        std::int64_t pages_rev_sum = 0;

        auto& tag_edges = input.tag_edges;

        const bool use_manifest = previous && !previous->articles.empty();
        const bool use_mvcc_delta = use_manifest && previous->max_publication_id > 0 &&
            previous->mvcc_fp.rev_tag.valid &&
            previous->mvcc_fp.rev_rights.valid &&
            previous->mvcc_fp.pub_rights.valid &&
            previous->mvcc_fp.rev_category.valid &&
            (!has_pub_media || previous->mvcc_fp.pub_media.valid) &&
            (!has_pub_cover || previous->mvcc_fp.pub_cover.valid) &&
            (!flags.article_publication_backdrop || previous->mvcc_fp.pub_backdrop.valid) &&
            previous->article_has_category.size() == previous->articles.size();
        if (use_manifest) {
            const std::size_t est = previous->articles.size() + 16;
            snap->articles.reserve(est);
            snap->article_index_by_id.reserve(est);
            snap->article_has_category.reserve(est);
            input.reused_revisions.reserve(est);
            if (!use_mvcc_delta) tag_edges.reserve(est * 4);
            input.raw_cats.reserve(previous->categories.size() + 4);
            input.raw_tags.reserve(previous->tags.size() + 4);
            if (!previous->published_media.empty()) {
                snap->published_media.reserve(previous->published_media.size() + 8);
                snap->articles_with_published_media.reserve(previous->articles_with_published_media.size() + 8);
            }
        }
        std::vector<std::uint32_t> slot_prev_index;
        std::size_t retained_prev_count = 0;
        bool has_non_monotonic_missing = false;
        if (use_manifest) {
            slot_prev_index.reserve(previous->articles.size() + 16);
        }
        struct MissingRevision { std::int32_t id; std::size_t slot; };
        std::vector<MissingRevision> missing;
        const auto assign_revision = [&](std::size_t slot, const pg::PgRowView& row, std::size_t first) {
            auto text = std::make_shared<contracts::PublishedRevisionText>();
            text->title = row.as_str(first);
            text->body_markdown = row.as_str(first + 1);
            text->summary = row.as_str(first + 2);
            ++snap->body_rows_read;
            snap->body_bytes_read += text->body_markdown.size();
            if (text->summary.empty()) {
                input.pending_summaries.emplace_back(slot, std::move(text));
            } else {
                snap->articles[slot].revision_text = std::move(text);
            }
        };
        // Static lookup table of SQL variants gives stable pointers for PgConnection L0 prepared-cache hits.
        // Variants 0..7: full/legacy manifest (with category + cover joins).
        // Variants 8..11: narrow warm manifest, ordered or restricted to one article.
        static const std::array<std::string, 12> kArtSqlVariants = [] {
            std::array<std::string, 12> arr{};
            for (std::size_t idx = 0; idx < 8; ++idx) {
                const bool m = (idx & 1u) != 0;
                const bool v = (idx & 2u) != 0;
                const bool c = (idx & 4u) != 0;
                arr[idx] = std::format(
                    "SELECT a.id, ap.revision, ap.publication_id, ap.publication_no, {}"
                    "       a.created_at, a.updated_at, ap.published_at, "
                    "       arc.category_id, "
                    "       {}, "
                    "       {} "
                    "FROM public.article_publication ap "
                    "JOIN public.article a ON a.id = ap.article_id "
                    "{} "
                    "LEFT JOIN public.article_revision_category arc ON arc.article_id = ap.article_id AND arc.revision = ap.revision "
                    "{} "
                    "{} "
                    "WHERE NOT a.deleted "
                    "ORDER BY a.created_at DESC, a.id DESC",
                    m ? "" : "       ar.title, ar.body, COALESCE(ar.author_summary, ''), ",
                    v ? "COALESCE(art.views, 0)::int4" : "0::int4",
                    c ? "apc.content_hash" : "NULL::bytea",
                    m ? "" : "JOIN public.article_revision ar ON ar.article_id = ap.article_id AND ar.revision = ap.revision",
                    v ? "LEFT JOIN public.article_read_total art ON art.article_id = a.id" : "",
                    c ? "LEFT JOIN public.article_publication_cover apc ON apc.article_id = ap.article_id AND apc.publication_id = ap.publication_id" : "");
            }
            for (std::size_t idx = 8; idx < 12; ++idx) {
                const bool views = (idx & 1u) != 0;
                arr[idx] = std::format(
                    "SELECT a.id, ap.revision, ap.publication_id, ap.publication_no, "
                    "       a.created_at, a.updated_at, ap.published_at, {} "
                    "FROM public.article_publication ap "
                    "JOIN public.article a ON a.id = ap.article_id "
                    "{} WHERE NOT a.deleted {}",
                    views ? "COALESCE(art.views, 0)::int4" : "0::int4",
                    views ? "LEFT JOIN public.article_read_total art ON art.article_id = a.id" : "",
                    idx < 10 ? "ORDER BY a.created_at DESC, a.id DESC" : "AND ap.article_id = $1");
            }
            return arr;
        }();
        // Single 1-row raw-table MVCC (ctid, xmin) fingerprint query (zero joins, ~1.0 ms for all aux tables).
        // Prepared on cold build and already cached on every subsequent warm rebuild.
        static const std::array<std::string, 8> kTableFpSqlVariants = [] {
            std::array<std::string, 8> arr{};
            for (std::size_t idx = 0; idx < 8; ++idx) {
                const bool m = (idx & 1u) != 0;
                const bool c = (idx & 2u) != 0;
                const bool b = (idx & 4u) != 0;
                std::string sel = "SELECT t1.c, t1.h0, t1.h1, t2.c, t2.h0, t2.h1, t3.c, t3.h0, t3.h1, t4.c, t4.h0, t4.h1";
                std::string frm =
                    " FROM (SELECT COUNT(*)::int8 c, COALESCE(BIT_XOR(pg_catalog.hashtidextended(ctid, 0)), 0)::int8 h0, "
                    "              COALESCE(BIT_XOR(pg_catalog.hashxidextended(xmin, 1)), 0)::int8 h1 FROM public.article_revision_tag) t1, "
                    "      (SELECT COUNT(*)::int8 c, COALESCE(BIT_XOR(pg_catalog.hashtidextended(ctid, 0)), 0)::int8 h0, "
                    "              COALESCE(BIT_XOR(pg_catalog.hashxidextended(xmin, 1)), 0)::int8 h1 FROM public.article_revision_rights) t2, "
                    "      (SELECT COUNT(*)::int8 c, COALESCE(BIT_XOR(pg_catalog.hashtidextended(ctid, 0)), 0)::int8 h0, "
                    "              COALESCE(BIT_XOR(pg_catalog.hashxidextended(xmin, 1)), 0)::int8 h1 FROM public.article_publication_rights) t3, "
                    "      (SELECT COUNT(*)::int8 c, COALESCE(BIT_XOR(pg_catalog.hashtidextended(ctid, 0)), 0)::int8 h0, "
                    "              COALESCE(BIT_XOR(pg_catalog.hashxidextended(xmin, 1)), 0)::int8 h1 FROM public.article_revision_category) t4";
                if (m) {
                    sel += ", t5.c, t5.h0, t5.h1";
                    frm += ", (SELECT COUNT(*)::int8 c, COALESCE(BIT_XOR(pg_catalog.hashtidextended(ctid, 0)), 0)::int8 h0, "
                           "          COALESCE(BIT_XOR(pg_catalog.hashxidextended(xmin, 1)), 0)::int8 h1 FROM public.article_publication_media) t5";
                }
                if (c) {
                    sel += ", t6.c, t6.h0, t6.h1";
                    frm += ", (SELECT COUNT(*)::int8 c, COALESCE(BIT_XOR(pg_catalog.hashtidextended(ctid, 0)), 0)::int8 h0, "
                           "          COALESCE(BIT_XOR(pg_catalog.hashxidextended(xmin, 1)), 0)::int8 h1 FROM public.article_publication_cover) t6";
                }
                if (b) {
                    sel += ", t7.c, t7.h0, t7.h1";
                    frm += ", (SELECT COUNT(*)::int8 c, COALESCE(BIT_XOR(pg_catalog.hashtidextended(ctid, 0)), 0)::int8 h0, "
                           "          COALESCE(BIT_XOR(pg_catalog.hashxidextended(xmin, 1)), 0)::int8 h1 FROM public.article_publication_backdrop) t7";
                }
                arr[idx] = sel + frm;
            }
            return arr;
        }();
        const std::size_t art_sql_idx = use_mvcc_delta
            ? (has_views_tbl ? 9uz : 8uz)
            : ((use_manifest ? 1uz : 0uz) | (has_views_tbl ? 2uz : 0uz) | (has_pub_cover ? 4uz : 0uz));
        const std::string_view art_sql = kArtSqlVariants[art_sql_idx];
        const std::size_t fp_sql_idx =
            (has_pub_media ? 1uz : 0uz) | (has_pub_cover ? 2uz : 0uz) | (flags.article_publication_backdrop ? 4uz : 0uz);
        const std::string_view fp_sql = kTableFpSqlVariants[fp_sql_idx];

        auto& raw_cats = input.raw_cats;
        auto& raw_tags = input.raw_tags;

        // Start the read transaction in the same pipeline as the snapshot inputs.
        const std::array prefetch_params{pg::PgParam::i64(use_manifest ? previous->max_publication_id : 0)};
        std::vector<pg::PgPipelineItem> pipe;
        pipe.reserve(24);
        pipe.push_back({"BEGIN ISOLATION LEVEL REPEATABLE READ READ ONLY", {}, {}, true});
        pipe.push_back({
            "SELECT pg_catalog.pg_current_snapshot()::text",
            {},
            [&](const pg::PgRowView& rv) { if (rv.size() > 0 && !rv.is_null(0)) snap->pg_xip_snapshot = rv.as_str(0); },
            false,
        });
        pipe.push_back({
            "SELECT COALESCE(MAX(publication_id), 0) FROM public.article_publication",
            {},
            [&](const pg::PgRowView& rv) { if (rv.size() > 0) snap->max_publication_id = rv.as_i64(0); },
            false,
        });
        if (flags.taxonomy_epoch) {
            pipe.push_back({
                "SELECT COALESCE(MAX(revision), 0) FROM public.taxonomy_epoch",
                {},
                [&tax_ep_rev](const pg::PgRowView& rv) { if (rv.size() > 0) tax_ep_rev = rv.as_i64(0); },
                false,
            });
        }
        if (flags.site_config_override) {
            pipe.push_back({
                "SELECT revision, seo_json, compliance_json FROM public.site_config_override WHERE singleton",
                {},
                [&](const pg::PgRowView& rv) {
                    if (rv.size() < 3) return;
                    std::int64_t crev = rv.as_i64(0);
                    cfg_rev += crev;
                    snap->seo.revision = crev;
                    snap->compliance.revision = crev;
                    if (!rv.is_null(1)) {
                        if (auto sj = json::parse(rv.as_str_view(1)); sj && sj->is_object()) {
                            auto& s = snap->seo;
                            for (auto [k, dst, ne] : std::array<std::tuple<std::string_view, std::string*, bool>, 19>{{
                                {"title", &s.title, true}, {"description", &s.description, false},
                                {"keywords", &s.keywords, false}, {"author", &s.author, false},
                                {"ogImage", &s.og_image, false}, {"faviconSvgUrl", &s.favicon_svg_url, false},
                                {"faviconIcoUrl", &s.favicon_ico_url, false}, {"faviconPngUrl", &s.favicon_png_url, false},
                                {"appleTouchIconUrl", &s.apple_touch_icon_url, false}, {"manifestName", &s.manifest_name, true},
                                {"manifestShortName", &s.manifest_short_name, true}, {"pwaIcon192Url", &s.pwa_icon_192_url, false},
                                {"pwaIcon512Url", &s.pwa_icon_512_url, false}, {"pwaMaskableIconUrl", &s.pwa_maskable_icon_url, false},
                                {"themeColor", &s.theme_color, true}, {"backgroundColor", &s.background_color, true},
                                {"siteLogoUrl", &s.site_logo_url, false}, {"siteLogoDarkUrl", &s.site_logo_dark_url, false},
                                {"siteWordmarkUrl", &s.site_wordmark_url, false}}}) {
                                sj->assign_if(k, *dst, ne);
                            }
                        }
                    }
                    if (!rv.is_null(2)) {
                        if (auto cj = json::parse(rv.as_str_view(2)); cj && cj->is_object()) {
                            auto& c = snap->compliance;
                            cj->assign_if("enabled", c.enabled);
                            cj->assign_if("copyrightStartYear", c.copyright_start_year);
                            for (auto [k, dst, ne] : std::array<std::tuple<std::string_view, std::string*, bool>, 12>{{
                                {"regionMode", &c.region_mode, true}, {"copyrightOwner", &c.copyright_owner, false},
                                {"copyrightText", &c.copyright_text, false}, {"contentLicenseName", &c.content_license_name, false},
                                {"contentLicenseUrl", &c.content_license_url, false}, {"icpRecordNumber", &c.icp_record_number, false},
                                {"icpRecordUrl", &c.icp_record_url, false}, {"policeRecordNumber", &c.police_record_number, false},
                                {"policeRecordUrl", &c.police_record_url, false}, {"policeBadgeIconUrl", &c.police_badge_icon_url, false},
                                {"operatorName", &c.operator_name, false}, {"contactEmail", &c.contact_email, false}}}) {
                                cj->assign_if(k, *dst, ne);
                            }
                        }
                    }
                },
                false,
            });
        }
        if (flags.site_page_content) {
            pipe.push_back({
                "SELECT slug, revision, markdown FROM public.site_page_content WHERE revision > 0 AND markdown IS NOT NULL",
                {},
                [&](const pg::PgRowView& rv) {
                    if (rv.size() < 3) return;
                    std::int64_t prev = rv.as_i64(1);
                    pages_rev_sum += prev;
                    db_pages[rv.as_str(0)] = {prev, rv.as_str(2)};
                },
                false,
            });
        }
        // Closed MVCC boundaries exclude any earlier outstanding writer. Only
        // the confirmed local transaction may have become visible in between.
        // Media staging can roll back one attempt before the successful write.
        const auto xid = mutation ? mutation->xid : 0;
        const bool eligible = use_mvcc_delta && mutation && mutation->article_id > 0 &&
            xid > 0 && xid < std::numeric_limits<std::int64_t>::max();
        const bool check_abort = eligible && previous->pg_xip_snapshot == std::format("{0}:{0}:", xid - 1);
        const bool probe_article = eligible &&
            (check_abort || previous->pg_xip_snapshot == std::format("{0}:{0}:", xid));
        bool gap_accounted = !check_abort;
        const std::array gap_params{pg::PgParam::i64(check_abort ? xid - 1 : 0)};
        if (check_abort) {
            pipe.push_back({
                "SELECT pg_catalog.pg_xact_status($1::bigint::text::xid8) = 'aborted'", gap_params,
                [&](const pg::PgRowView& row) { gap_accounted = row.as_bool(0); }, false,
            });
        }
        const std::array point_params{pg::PgParam::i32(mutation ? mutation->article_id : 0)};
        std::optional<contracts::PublishedArticleRecord> point;
        if (probe_article) {
            pipe.push_back({
                kArtSqlVariants[art_sql_idx + 2], point_params,
                [&](const pg::PgRowView& row) {
                    ++snap->manifest_rows_read;
                    if (row.size() != 8 || point || row.as_i32(0) != mutation->article_id) {
                        throw ProtocolError("Invalid single-article manifest");
                    }
                    auto& rec = point.emplace();
                    rec.id = row.as_i32(0);
                    rec.revision = row.as_i64(1);
                    rec.revision_no = static_cast<std::int32_t>(std::min<std::int64_t>(rec.revision, 2'000'000'000LL));
                    rec.published_generation = row.as_i64(2);
                    rec.publication_no = row.as_i32(3, 1);
                    rec.created_at_ms = row.as_unix_ms(4);
                    rec.updated_at_ms = row.as_unix_ms(5);
                    rec.published_at_ms = row.as_unix_ms(6);
                    rec.views = row.as_i32(7);
                }, false,
            });
        }
        const auto manifest_index = pipe.size();
        pipe.push_back({
            art_sql,
            {},
            [&](const pg::PgRowView& rv) {
                ++snap->manifest_rows_read;
                const std::size_t min_cols = use_mvcc_delta ? 8u : (use_manifest ? 10u : 13u);
                if (rv.size() < min_cols) return;
                contracts::PublishedArticleRecord rec;
                rec.id = rv.as_i32(0);
                rec.revision = rv.as_i64(1);
                rec.revision_no = static_cast<std::int32_t>(std::min<std::int64_t>(rec.revision, 2'000'000'000LL));
                rec.published_generation = rv.as_i64(2);
                rec.publication_no = rv.as_i32(3, 1);
                const auto slot = snap->articles.size();
                snap->article_index_by_id.emplace(rec.id, slot);
                if (use_manifest) {
                    const auto old = previous->article_index_by_id.find(rec.id);
                    if (old != previous->article_index_by_id.end() &&
                        previous->articles[old->second].revision == rec.revision &&
                        previous->articles[old->second].published_generation == rec.published_generation) {
                        input.reused_revisions.emplace_back(slot, old->second);
                        slot_prev_index.push_back(static_cast<std::uint32_t>(old->second));
                        if (rec.published_generation <= previous->max_publication_id) {
                            ++retained_prev_count;
                        } else {
                            has_non_monotonic_missing = true;
                        }
                    } else {
                        missing.push_back({rec.id, slot});
                        slot_prev_index.push_back(std::numeric_limits<std::uint32_t>::max());
                        if (rec.published_generation <= previous->max_publication_id) {
                            has_non_monotonic_missing = true;
                        }
                    }
                }
                if (use_mvcc_delta) {
                    rec.created_at_ms = rv.as_unix_ms(4);
                    rec.updated_at_ms = rv.as_unix_ms(5);
                    rec.published_at_ms = rv.as_unix_ms(6);
                    rec.views = rv.as_i32(7);
                    snap->article_has_category.push_back(0);
                } else {
                    const std::size_t metadata = use_manifest ? 4 : 7;
                    rec.created_at_ms = rv.as_unix_ms(metadata);
                    rec.updated_at_ms = rv.as_unix_ms(metadata + 1);
                    rec.published_at_ms = rv.as_unix_ms(metadata + 2);
                    rec.category_id = rv.as_i32(metadata + 3);
                    snap->article_has_category.push_back(!rv.is_null(metadata + 3) ? 1u : 0u);
                    rec.views = rv.as_i32(metadata + 4);
                    if (!rv.is_null(metadata + 5)) {
                        std::string cover_hex;
                        if (rv.is_binary(metadata + 5)) {
                            const auto raw_hash = rv.as_bytes_view(metadata + 5);
                            if (!raw_hash.empty()) cover_hex = to_lower_hex(raw_hash);
                        } else {
                            const auto raw_hash = rv.as_bytes(metadata + 5);
                            if (!raw_hash.empty()) cover_hex = to_lower_hex(raw_hash);
                        }
                        if (!cover_hex.empty()) {
                            rec.cover_url = std::format("/public-media/{}/{}/{}", rec.id, rec.published_generation, cover_hex);
                        }
                    }
                }
                snap->articles.push_back(std::move(rec));
                if (!use_manifest) assign_revision(slot, rv, 4);
            },
            false,
        });
        pipe.push_back({
            fp_sql,
            {},
            [&](const pg::PgRowView& rv) {
                auto read_fp = [&](std::size_t base, SnapshotXorDigest& dst) {
                    if (base + 2 >= rv.size()) return;
                    dst.count = rv.as_i64(base);
                    dst.h0 = static_cast<std::uint64_t>(rv.as_i64(base + 1));
                    dst.h1 = static_cast<std::uint64_t>(rv.as_i64(base + 2));
                    dst.valid = true;
                };
                read_fp(0, snap->mvcc_fp.rev_tag);
                read_fp(3, snap->mvcc_fp.rev_rights);
                read_fp(6, snap->mvcc_fp.pub_rights);
                read_fp(9, snap->mvcc_fp.rev_category);
                std::size_t col = 12;
                if (has_pub_media) { read_fp(col, snap->mvcc_fp.pub_media); col += 3; }
                if (has_pub_cover) { read_fp(col, snap->mvcc_fp.pub_cover); col += 3; }
                if (flags.article_publication_backdrop) { read_fp(col, snap->mvcc_fp.pub_backdrop); col += 3; }
            },
            false,
        });

        static constexpr std::string_view kCatFullSql =
            "SELECT ap.article_id, arc.category_id "
            "FROM public.article_publication ap "
            "JOIN public.article a ON a.id = ap.article_id "
            "JOIN public.article_revision_category arc ON arc.article_id = ap.article_id AND arc.revision = ap.revision "
            "WHERE NOT a.deleted";
        static constexpr std::string_view kCatDeltaSql =
            "SELECT ap.article_id, arc.category_id, "
            "       pg_catalog.hashtidextended(arc.ctid, 0), pg_catalog.hashxidextended(arc.xmin, 1) "
            "FROM public.article_publication ap "
            "JOIN public.article a ON a.id = ap.article_id "
            "JOIN public.article_revision_category arc ON arc.article_id = ap.article_id AND arc.revision = ap.revision "
            "WHERE NOT a.deleted AND ap.publication_id > $1";

        static constexpr std::string_view kCoverFullSql =
            "SELECT ap.article_id, apc.content_hash "
            "FROM public.article_publication ap "
            "JOIN public.article a ON a.id = ap.article_id "
            "JOIN public.article_publication_cover apc ON apc.article_id = ap.article_id AND apc.publication_id = ap.publication_id "
            "WHERE NOT a.deleted";
        static constexpr std::string_view kCoverDeltaSql =
            "SELECT ap.article_id, apc.content_hash, "
            "       pg_catalog.hashtidextended(apc.ctid, 0), pg_catalog.hashxidextended(apc.xmin, 1) "
            "FROM public.article_publication ap "
            "JOIN public.article a ON a.id = ap.article_id "
            "JOIN public.article_publication_cover apc ON apc.article_id = ap.article_id AND apc.publication_id = ap.publication_id "
            "WHERE NOT a.deleted AND ap.publication_id > $1";

        static constexpr std::string_view kTagEdgesFullSql =
            "SELECT (ap.article_id::bigint << 32) | (artg.tag_id::bigint & 4294967295) "
            "FROM public.article_publication ap "
            "JOIN public.article a ON a.id = ap.article_id "
            "JOIN public.article_revision_tag artg ON artg.article_id = ap.article_id AND artg.revision = ap.revision "
            "WHERE NOT a.deleted";
        static constexpr std::string_view kTagEdgesDeltaSql =
            "SELECT (ap.article_id::bigint << 32) | (artg.tag_id::bigint & 4294967295), "
            "       pg_catalog.hashtidextended(artg.ctid, 0), pg_catalog.hashxidextended(artg.xmin, 1) "
            "FROM public.article_publication ap "
            "JOIN public.article a ON a.id = ap.article_id "
            "JOIN public.article_revision_tag artg ON artg.article_id = ap.article_id AND artg.revision = ap.revision "
            "WHERE NOT a.deleted AND ap.publication_id > $1";

        static constexpr std::string_view kRightsFullSql =
            "SELECT apr.article_id, apr.id, arr.enabled, arr.license_type, arr.copyright_holder, "
            "       arr.copyright_year, arr.rights_statement, arr.attribution_template, arr.copy_policy, "
            "       arr.max_excerpt_chars, arr.allow_code_copy, arr.show_public_badge, arr.proof_binding_enabled "
            "FROM public.article_publication ap "
            "JOIN public.article a ON a.id = ap.article_id "
            "JOIN public.article_publication_rights apr ON apr.publication_id = ap.publication_id "
            "JOIN public.article_revision_rights arr ON arr.article_id = apr.article_id AND arr.revision = apr.revision "
            "WHERE NOT a.deleted";
        static constexpr std::string_view kRightsDeltaSql =
            "SELECT apr.article_id, apr.id, arr.enabled, arr.license_type, arr.copyright_holder, "
            "       arr.copyright_year, arr.rights_statement, arr.attribution_template, arr.copy_policy, "
            "       arr.max_excerpt_chars, arr.allow_code_copy, arr.show_public_badge, arr.proof_binding_enabled, "
            "       pg_catalog.hashtidextended(arr.ctid, 0), pg_catalog.hashxidextended(arr.xmin, 1), "
            "       pg_catalog.hashtidextended(apr.ctid, 0), pg_catalog.hashxidextended(apr.xmin, 1) "
            "FROM public.article_publication ap "
            "JOIN public.article a ON a.id = ap.article_id "
            "JOIN public.article_publication_rights apr ON apr.publication_id = ap.publication_id "
            "JOIN public.article_revision_rights arr ON arr.article_id = apr.article_id AND arr.revision = apr.revision "
            "WHERE NOT a.deleted AND ap.publication_id > $1";

        static constexpr std::string_view kMediaFullSql =
            "SELECT apm.article_id, apm.publication_id, apm.content_hash, apm.format, apm.length, "
            "       apm.ordinal, apm.width, apm.height "
            "FROM public.article_publication_media apm "
            "JOIN public.article_publication ap ON ap.article_id = apm.article_id AND ap.publication_id = apm.publication_id "
            "JOIN public.article a ON a.id = ap.article_id WHERE NOT a.deleted";
        static constexpr std::string_view kMediaDeltaSql =
            "SELECT apm.article_id, apm.publication_id, apm.content_hash, apm.format, apm.length, "
            "       apm.ordinal, apm.width, apm.height, "
            "       pg_catalog.hashtidextended(apm.ctid, 0), pg_catalog.hashxidextended(apm.xmin, 1) "
            "FROM public.article_publication_media apm "
            "JOIN public.article_publication ap ON ap.article_id = apm.article_id AND ap.publication_id = apm.publication_id "
            "JOIN public.article a ON a.id = ap.article_id WHERE NOT a.deleted AND ap.publication_id > $1";

        static constexpr std::string_view kBackdropFullSql =
            "SELECT apb.article_id, apb.baked_pack "
            "FROM public.article_publication_backdrop apb "
            "JOIN public.article_publication ap ON ap.article_id = apb.article_id AND ap.publication_id = apb.publication_id "
            "JOIN public.article a ON a.id = ap.article_id WHERE NOT a.deleted";
        static constexpr std::string_view kBackdropDeltaSql =
            "SELECT apb.article_id, apb.baked_pack, "
            "       pg_catalog.hashtidextended(apb.ctid, 0), pg_catalog.hashxidextended(apb.xmin, 1) "
            "FROM public.article_publication_backdrop apb "
            "JOIN public.article_publication ap ON ap.article_id = apb.article_id AND ap.publication_id = apb.publication_id "
            "JOIN public.article a ON a.id = ap.article_id WHERE NOT a.deleted AND ap.publication_id > $1";

        auto on_cat_row = [&snap](const pg::PgRowView& rv, SnapshotXorDigest* delta_acc) {
            if (rv.size() < 2) return;
            if (delta_acc && rv.size() >= 4) {
                delta_acc->xor_in(1, static_cast<std::uint64_t>(rv.as_i64(2)), static_cast<std::uint64_t>(rv.as_i64(3)));
            }
            const auto ait = snap->article_index_by_id.find(rv.as_i32(0));
            if (ait == snap->article_index_by_id.end()) return;
            const std::size_t slot = ait->second;
            snap->articles[slot].category_id = rv.as_i32(1);
            snap->article_has_category[slot] = !rv.is_null(1) ? 1u : 0u;
        };
        auto on_cover_row = [&snap](const pg::PgRowView& rv, SnapshotXorDigest* delta_acc) {
            if (rv.size() < 2) return;
            if (delta_acc && rv.size() >= 4) {
                delta_acc->xor_in(1, static_cast<std::uint64_t>(rv.as_i64(2)), static_cast<std::uint64_t>(rv.as_i64(3)));
            }
            if (rv.is_null(1)) return;
            const auto ait = snap->article_index_by_id.find(rv.as_i32(0));
            if (ait == snap->article_index_by_id.end()) return;
            auto& rec = snap->articles[ait->second];
            std::string cover_hex;
            if (rv.is_binary(1)) {
                const auto raw_hash = rv.as_bytes_view(1);
                if (!raw_hash.empty()) cover_hex = to_lower_hex(raw_hash);
            } else {
                const auto raw_hash = rv.as_bytes(1);
                if (!raw_hash.empty()) cover_hex = to_lower_hex(raw_hash);
            }
            if (!cover_hex.empty()) {
                rec.cover_url = std::format("/public-media/{}/{}/{}", rec.id, rec.published_generation, cover_hex);
            }
        };
        auto on_tag_edge_row = [&tag_edges](const pg::PgRowView& rv, SnapshotXorDigest* delta_acc) {
            if (rv.size() < 1) return;
            tag_edges.push_back(static_cast<std::uint64_t>(rv.as_i64(0)));
            if (delta_acc && rv.size() >= 3) {
                delta_acc->xor_in(1, static_cast<std::uint64_t>(rv.as_i64(1)), static_cast<std::uint64_t>(rv.as_i64(2)));
            }
        };
        auto on_rights_row = [&snap, use_manifest, previous, &slot_prev_index](
            const pg::PgRowView& rv, SnapshotXorDigest* delta_rev_acc, SnapshotXorDigest* delta_pub_acc) {
            if (rv.size() < 13) return;
            if (delta_rev_acc && delta_pub_acc && rv.size() >= 17) {
                delta_rev_acc->xor_in(1, static_cast<std::uint64_t>(rv.as_i64(13)), static_cast<std::uint64_t>(rv.as_i64(14)));
                delta_pub_acc->xor_in(1, static_cast<std::uint64_t>(rv.as_i64(15)), static_cast<std::uint64_t>(rv.as_i64(16)));
            }
            const auto ait = snap->article_index_by_id.find(rv.as_i32(0));
            if (ait == snap->article_index_by_id.end()) return;
            const std::size_t slot = ait->second;
            if (use_manifest && slot < slot_prev_index.size()) {
                const std::uint32_t pslot = slot_prev_index[slot];
                if (pslot != std::numeric_limits<std::uint32_t>::max() && previous->articles[pslot].rights) {
                    const auto& pr = *previous->articles[pslot].rights;
                    if (pr.snapshot_id == rv.as_i64(1) &&
                        pr.enabled == rv.as_bool(2) &&
                        pr.copyright_year == rv.as_i32(5) &&
                        pr.max_excerpt_chars == rv.as_i32(9) &&
                        pr.allow_code_copy == rv.as_bool(10) &&
                        pr.show_public_badge == rv.as_bool(11) &&
                        pr.proof_binding_enabled == rv.as_bool(12) &&
                        pr.license_type == rv.as_str_view(3) &&
                        pr.copyright_holder == rv.as_str_view(4) &&
                        pr.rights_statement == rv.as_str_view(6) &&
                        pr.attribution_template == rv.as_str_view(7) &&
                        pr.copy_policy == rv.as_str_view(8)) [[likely]] {
                        snap->articles[slot].rights = previous->articles[pslot].rights;
                        return;
                    }
                }
            }
            auto rs = std::make_shared<contracts::ArticleRightsSummary>();
            rs->snapshot_id = rv.as_i64(1);
            rs->enabled = rv.as_bool(2);
            rs->license_type = rv.as_str(3);
            rs->copyright_holder = rv.as_str(4);
            rs->copyright_year = rv.as_i32(5);
            rs->rights_statement = rv.as_str(6);
            rs->attribution_template = rv.as_str(7);
            rs->copy_policy = rv.as_str(8);
            rs->max_excerpt_chars = rv.as_i32(9);
            rs->allow_code_copy = rv.as_bool(10);
            rs->show_public_badge = rv.as_bool(11);
            rs->proof_binding_enabled = rv.as_bool(12);
            snap->articles[slot].rights = std::move(rs);
        };
        auto on_media_row = [&snap, &media = input.media_by_article](
            const pg::PgRowView& rv, SnapshotXorDigest* delta_acc) {
            if (rv.size() < 8) return;
            if (delta_acc && rv.size() >= 10) {
                delta_acc->xor_in(1, static_cast<std::uint64_t>(rv.as_i64(8)), static_cast<std::uint64_t>(rv.as_i64(9)));
            }
            PublishedMediaKey key{};
            if (rv.is_binary(2)) {
                auto dig = rv.as_bytes_view(2);
                if (dig.size() != 48) return;
                std::memcpy(key.digest.data(), dig.data(), 48);
            } else {
                auto dig = rv.as_bytes(2);
                if (dig.size() != 48) return;
                std::memcpy(key.digest.data(), dig.data(), 48);
            }
            key.article_id = rv.as_i32(0);
            key.publication_id = rv.as_i64(1);
            const auto format = rv.as_i16(3);
            const auto length = rv.as_i32(4);
            snap->published_media.emplace(key, PublishedMediaMeta{format, static_cast<std::size_t>(length)});
            snap->articles_with_published_media.insert(key.article_id);
            media[key.article_id].push_back({key.digest, rv.as_i32(5), format, length, rv.as_i32(6), rv.as_i32(7)});
        };
        auto on_backdrop_row = [&snap](const pg::PgRowView& rv, SnapshotXorDigest* delta_acc) {
            if (rv.size() < 2) return;
            if (delta_acc && rv.size() >= 4) {
                delta_acc->xor_in(1, static_cast<std::uint64_t>(rv.as_i64(2)), static_cast<std::uint64_t>(rv.as_i64(3)));
            }
            if (rv.is_null(1)) return;
            const auto ait = snap->article_index_by_id.find(rv.as_i32(0));
            if (ait == snap->article_index_by_id.end()) return;
            std::vector<std::uint8_t> pack;
            if (rv.is_binary(1)) {
                auto bv = rv.as_bytes_view(1);
                pack.assign(bv.begin(), bv.end());
            } else {
                pack = rv.as_bytes(1);
            }
            if (!pack.empty()) snap->articles[ait->second].backdrop_pack = std::move(pack);
        };

        if (!use_mvcc_delta) {
            pipe.push_back({kTagEdgesFullSql, {}, [&](const pg::PgRowView& rv) { on_tag_edge_row(rv, nullptr); }, false});
            pipe.push_back({kRightsFullSql, {}, [&](const pg::PgRowView& rv) { on_rights_row(rv, nullptr, nullptr); }, false});
            if (has_pub_media) {
                pipe.push_back({kMediaFullSql, {}, [&](const pg::PgRowView& rv) { on_media_row(rv, nullptr); }, false});
            }
            if (flags.article_publication_backdrop) {
                pipe.push_back({kBackdropFullSql, {}, [&](const pg::PgRowView& rv) { on_backdrop_row(rv, nullptr); }, false});
            }
        }
        pipe.push_back({
            "SELECT id, name, COALESCE(description, '') FROM public.category ORDER BY id ASC",
            {},
            [&raw_cats](const pg::PgRowView& rv) {
                if (rv.size() >= 3) raw_cats.push_back({rv.as_i32(0), rv.as_str(1), rv.as_str(2)});
            },
            false,
        });
        pipe.push_back({
            "SELECT id, name, COALESCE(description, '') FROM public.tag ORDER BY id ASC",
            {},
            [&raw_tags](const pg::PgRowView& rv) {
                if (rv.size() >= 3) raw_tags.push_back({rv.as_i32(0), rv.as_str(1), rv.as_str(2)});
            },
            false,
        });

        if (use_manifest && previous->max_publication_id > 0) {
            // Bound the publication index scan before filtering deleted articles. Skipped
            // candidates can leave a visible revision for the same-snapshot fallback.
            pipe.push_back({
                "SELECT wanted.article_id, wanted.revision, wanted.publication_id, ar.title, ar.body, "
                "       COALESCE(ar.author_summary, '') "
                "FROM ("
                "  SELECT ap.article_id, ap.revision, ap.publication_id "
                "  FROM public.article_publication ap WHERE ap.publication_id > $1 "
                "  ORDER BY ap.publication_id DESC LIMIT 8"
                ") wanted JOIN public.article a ON a.id = wanted.article_id AND NOT a.deleted "
                "JOIN public.article_revision ar "
                "  ON (ar.article_id, ar.revision) = (wanted.article_id, wanted.revision)",
                prefetch_params,
                [&](const pg::PgRowView& rv) {
                    if (rv.size() != 6 || rv.is_null(0) || rv.is_null(1) || rv.is_null(2) ||
                        rv.is_null(3) || rv.is_null(4)) {
                        throw ProtocolError("Invalid snapshot revision prefetch result");
                    }
                    const auto found = std::ranges::find(missing, rv.as_i32(0), &MissingRevision::id);
                    if (found == missing.end()) {
                        throw ProtocolError("Unexpected snapshot revision prefetch result");
                    }
                    const auto& rec = snap->articles[found->slot];
                    if (rec.revision != rv.as_i64(1) || rec.published_generation != rv.as_i64(2)) {
                        throw ProtocolError("Mismatched snapshot revision prefetch result");
                    }
                    assign_revision(found->slot, rv, 3);
                    *found = missing.back();
                    missing.pop_back();
                },
                false,
            });
        }

        SnapshotXorDigest delta_cat{};
        SnapshotXorDigest delta_cover{};
        SnapshotXorDigest delta_tag{};
        SnapshotXorDigest delta_rev_rights{};
        SnapshotXorDigest delta_pub_rights{};
        SnapshotXorDigest delta_media{};
        SnapshotXorDigest delta_backdrop{};
        // Fold indexed ap.publication_id > $1 delta queries directly into the main pipeline (strict FIFO after
        // manifest population) to eliminate the separate delta_pipe RTT. For MonotonicPublish, also append an
        // optimistic COMMIT so the >99% single-publish refresh completes in 1 PG RTT total (falling back once
        // to an open REPEATABLE READ tx if >8 concurrent publishes or out-of-band SQL mutations occurred).
        const bool optimistic_commit = use_mvcc_delta && allow_optimistic_commit && hint == RefreshHint::MonotonicPublish;
        if (use_mvcc_delta) {
            pipe.push_back({kCatDeltaSql, prefetch_params, [&](const pg::PgRowView& rv) { on_cat_row(rv, &delta_cat); }, false});
            if (has_pub_cover) {
                pipe.push_back({kCoverDeltaSql, prefetch_params, [&](const pg::PgRowView& rv) { on_cover_row(rv, &delta_cover); }, false});
            }
            pipe.push_back({kTagEdgesDeltaSql, prefetch_params, [&](const pg::PgRowView& rv) { on_tag_edge_row(rv, &delta_tag); }, false});
            pipe.push_back({kRightsDeltaSql, prefetch_params, [&](const pg::PgRowView& rv) { on_rights_row(rv, &delta_rev_rights, &delta_pub_rights); }, false});
            if (has_pub_media) {
                pipe.push_back({kMediaDeltaSql, prefetch_params, [&](const pg::PgRowView& rv) { on_media_row(rv, &delta_media); }, false});
            }
            if (flags.article_publication_backdrop) {
                pipe.push_back({kBackdropDeltaSql, prefetch_params, [&](const pg::PgRowView& rv) { on_backdrop_row(rv, &delta_backdrop); }, false});
            }
            if (optimistic_commit) {
                pipe.push_back({"COMMIT", {}, {}, true});
            }
        }

        const auto merge_article = [&] {
            if (!gap_accounted || snap->pg_xip_snapshot != std::format("{0}:{0}:", xid + 1)) return false;
            const auto& articles = previous->articles;
            std::size_t insert_at = articles.size();
            if (point) {
                const auto old = previous->article_index_by_id.find(point->id);
                if (old != previous->article_index_by_id.end()) {
                    // Author publication never changes created_at.
                    insert_at = old->second;
                    if (articles[insert_at].created_at_ms != point->created_at_ms) return false;
                } else {
                    const auto pos = std::ranges::lower_bound(articles, point->created_at_ms, std::greater{},
                        &contracts::PublishedArticleRecord::created_at_ms);
                    // PostgreSQL orders by microseconds. A millisecond tie needs its exact order.
                    if (pos != articles.end() && pos->created_at_ms == point->created_at_ms) return false;
                    insert_at = static_cast<std::size_t>(pos - articles.begin());
                }
                if (point->published_generation <= previous->max_publication_id) return false;
            }
            for (std::size_t i = 0; i <= articles.size(); ++i) {
                if (point && i == insert_at) {
                    const auto slot = snap->articles.size();
                    snap->article_index_by_id.emplace(point->id, slot);
                    snap->article_has_category.push_back(0);
                    slot_prev_index.push_back(std::numeric_limits<std::uint32_t>::max());
                    missing.push_back({point->id, slot});
                    snap->articles.push_back(std::move(*point));
                }
                if (i == articles.size() || articles[i].id == mutation->article_id) continue;
                const auto& old = articles[i];
                const auto slot = snap->articles.size();
                snap->article_index_by_id.emplace(old.id, slot);
                snap->article_has_category.push_back(0);
                slot_prev_index.push_back(static_cast<std::uint32_t>(i));
                input.reused_revisions.emplace_back(slot, i);
                ++retained_prev_count;
                auto& rec = snap->articles.emplace_back();
                rec.id = old.id;
                rec.revision = old.revision;
                rec.revision_no = old.revision_no;
                rec.published_generation = old.published_generation;
                rec.publication_no = old.publication_no;
                rec.created_at_ms = old.created_at_ms;
                rec.updated_at_ms = old.updated_at_ms;
                rec.published_at_ms = old.published_at_ms;
                rec.views = old.views;
            }
            return true;
        };
        try {
            auto remaining = std::span(pipe);
            if (probe_article) {
                db.execute_pipeline_discard(remaining.first(manifest_index));
                remaining = remaining.subspan(manifest_index + (merge_article() ? 1 : 0));
            }
            db.execute_pipeline_discard(remaining);
        } catch (...) {
            if (db.in_transaction()) {
                pg::PgTransaction cleanup(db, pg::PgTransaction::AlreadyBegun{});
            }
            throw;
        }
        std::optional<pg::PgTransaction> tx_opt;
        if (!optimistic_commit) {
            tx_opt.emplace(db, pg::PgTransaction::AlreadyBegun{});
        }

        // Verify 128-bit raw-table MVCC (ctid, xmin) fingerprints inside the same REPEATABLE READ snapshot.
        // Zero-change warm rebuilds skip all auxiliary queries completely; publishes verify folded delta XOR
        // identity in 1 RTT; any direct-SQL in-place mutation or non-monotonic restore falls back per-table.
        if (use_mvcc_delta) {
            const auto& cur_fp = snap->mvcc_fp;
            const auto& prev_fp = previous->mvcc_fp;
            const bool empty_cat = (cur_fp.rev_category.count == 0);
            const bool empty_cover = !has_pub_cover || (cur_fp.pub_cover.count == 0);
            const bool empty_tag = (cur_fp.rev_tag.count == 0);
            const bool empty_rights = (cur_fp.pub_rights.count == 0 || cur_fp.rev_rights.count == 0);
            const bool empty_media = !has_pub_media || (cur_fp.pub_media.count == 0);
            const bool empty_backdrop = !flags.article_publication_backdrop || (cur_fp.pub_backdrop.count == 0);

            const bool can_try_delta = !has_non_monotonic_missing && snap->max_publication_id > previous->max_publication_id;

            auto fp_verified = [&](const SnapshotXorDigest& cur, const SnapshotXorDigest& prev,
                                   const SnapshotXorDigest& delta) noexcept -> bool {
                if (has_non_monotonic_missing || !cur.valid || !prev.valid) return false;
                if (cur.matches(prev)) return true;
                if (!can_try_delta) return false;
                SnapshotXorDigest expected = prev;
                expected.xor_in(delta.count, delta.h0, delta.h1);
                return cur.matches(expected);
            };

            const bool cat_reused = !empty_cat && fp_verified(cur_fp.rev_category, prev_fp.rev_category, delta_cat);
            const bool cover_reused = !empty_cover && fp_verified(cur_fp.pub_cover, prev_fp.pub_cover, delta_cover);
            const bool tags_reused = !empty_tag && fp_verified(cur_fp.rev_tag, prev_fp.rev_tag, delta_tag);
            const bool rights_reused = !empty_rights &&
                fp_verified(cur_fp.rev_rights, prev_fp.rev_rights, delta_rev_rights) &&
                fp_verified(cur_fp.pub_rights, prev_fp.pub_rights, delta_pub_rights);
            const bool media_reused = !empty_media && fp_verified(cur_fp.pub_media, prev_fp.pub_media, delta_media);
            const bool backdrop_reused = !empty_backdrop && fp_verified(cur_fp.pub_backdrop, prev_fp.pub_backdrop, delta_backdrop);

            const bool need_fallback = (!empty_cat && !cat_reused) || (!empty_cover && !cover_reused) ||
                (!empty_tag && !tags_reused) || (!empty_rights && !rights_reused) ||
                (!empty_media && !media_reused) || (!empty_backdrop && !backdrop_reused);
            if (optimistic_commit && (need_fallback || !missing.empty())) {
                return load_snapshot_inputs(db, previous, RefreshHint::DirtyMutation, /*allow_optimistic_commit=*/false);
            }

            std::vector<pg::PgPipelineItem> fallback_pipe;
            if (!empty_cat && !cat_reused) {
                for (std::size_t i = 0; i < snap->articles.size(); ++i) {
                    snap->articles[i].category_id = 0;
                    snap->article_has_category[i] = 0;
                }
                fallback_pipe.push_back({kCatFullSql, {}, [&](const pg::PgRowView& rv) { on_cat_row(rv, nullptr); }, false});
            }
            if (!empty_cover && !cover_reused) {
                for (auto& a : snap->articles) a.cover_url.clear();
                fallback_pipe.push_back({kCoverFullSql, {}, [&](const pg::PgRowView& rv) { on_cover_row(rv, nullptr); }, false});
            }
            if (!empty_tag && !tags_reused) {
                tag_edges.clear();
                fallback_pipe.push_back({kTagEdgesFullSql, {}, [&](const pg::PgRowView& rv) { on_tag_edge_row(rv, nullptr); }, false});
            }
            if (!empty_rights && !rights_reused) {
                for (auto& a : snap->articles) a.rights.reset();
                fallback_pipe.push_back({kRightsFullSql, {}, [&](const pg::PgRowView& rv) { on_rights_row(rv, nullptr, nullptr); }, false});
            }
            if (!empty_media && !media_reused) {
                snap->published_media.clear();
                snap->articles_with_published_media.clear();
                snap->public_article_media_frames.clear();
                input.media_by_article.clear();
                fallback_pipe.push_back({kMediaFullSql, {}, [&](const pg::PgRowView& rv) { on_media_row(rv, nullptr); }, false});
            }
            if (!empty_backdrop && !backdrop_reused) {
                for (auto& a : snap->articles) a.backdrop_pack.clear();
                fallback_pipe.push_back({kBackdropFullSql, {}, [&](const pg::PgRowView& rv) { on_backdrop_row(rv, nullptr); }, false});
            }
            if (!fallback_pipe.empty()) {
                if (missing.empty()) {
                    tx_opt->commit_fused_discard(fallback_pipe);
                } else {
                    db.execute_pipeline_discard(fallback_pipe);
                }
            }

            if (cat_reused) {
                input.reuse_retained_categories = true;
                for (const auto& [slot, pslot] : input.reused_revisions) {
                    snap->articles[slot].category_id = previous->articles[pslot].category_id;
                    snap->article_has_category[slot] = previous->article_has_category[pslot];
                }
            }
            if (cover_reused) {
                for (const auto& [slot, pslot] : input.reused_revisions) {
                    if (!previous->articles[pslot].cover_url.empty()) {
                        snap->articles[slot].cover_url = previous->articles[pslot].cover_url;
                    }
                }
            }
            if (tags_reused) {
                input.reuse_retained_tags = true;
            }
            if (rights_reused) {
                for (const auto& [slot, pslot] : input.reused_revisions) {
                    snap->articles[slot].rights = previous->articles[pslot].rights;
                }
            }
            if (media_reused && !previous->published_media.empty()) {
                const bool all_prev_retained = (retained_prev_count == previous->articles.size());
                for (const auto& [mkey, mmeta] : previous->published_media) {
                    bool keep = all_prev_retained;
                    if (!keep) {
                        if (auto ait = snap->article_index_by_id.find(mkey.article_id);
                            ait != snap->article_index_by_id.end() &&
                            slot_prev_index[ait->second] != std::numeric_limits<std::uint32_t>::max()) {
                            keep = true;
                        }
                    }
                    if (keep) {
                        snap->published_media.emplace(mkey, mmeta);
                        snap->articles_with_published_media.insert(mkey.article_id);
                    }
                }
                for (const auto& [aid, frame] : previous->public_article_media_frames) {
                    if (snap->articles_with_published_media.contains(aid) && !input.media_by_article.contains(aid)) {
                        snap->public_article_media_frames.emplace(aid, frame);
                    }
                }
            }
            if (backdrop_reused) {
                for (const auto& [slot, pslot] : input.reused_revisions) {
                    if (!previous->articles[pslot].backdrop_pack.empty()) {
                        snap->articles[slot].backdrop_pack = previous->articles[pslot].backdrop_pack;
                    }
                }
            }
        }

        // Resolve any other changes against the same repeatable-read view.
        // Ordinality maps results back to manifest slots without relying on result order.
        constexpr std::size_t kBodyBatch = 1024;
        const std::size_t prefetched = snap->body_rows_read;
        for (std::size_t offset = 0; offset < missing.size();) {
            const auto batch = std::span(missing).subspan(offset).first(
                std::min(kBodyBatch, missing.size() - offset));
            std::array<std::int32_t, kBodyBatch> ids;
            std::ranges::transform(batch, ids.begin(), &MissingRevision::id);
            const std::array params{pg::PgParam::i32_array(std::span(ids).first(batch.size()))};
            (void)db.query_each(
                "SELECT wanted.ord, ar.title, ar.body, COALESCE(ar.author_summary, '') FROM unnest($1::int4[]) WITH ORDINALITY AS wanted(id, ord) "
                "JOIN public.article_publication ap ON ap.article_id = wanted.id "
                "JOIN public.article_revision ar ON (ar.article_id, ar.revision) = (ap.article_id, ap.revision)",
                params, [&](const pg::PgRowView& rv) {
                    const auto ord = rv.as_i64(0);
                    if (rv.size() != 4 || ord < 1 || static_cast<std::size_t>(ord) > batch.size() ||
                        rv.is_null(1) || rv.is_null(2)) {
                        throw ProtocolError("Invalid snapshot revision result");
                    }
                    assign_revision(batch[static_cast<std::size_t>(ord) - 1].slot, rv, 1);
                });
            offset += batch.size();
            if (snap->body_rows_read != prefetched + offset) throw ProtocolError("Incomplete snapshot revision result");
        }
        if (tx_opt && tx_opt->is_active()) tx_opt->commit();

        // A high-water publication ID does not identify the visible set: retracting
        // an earlier publication can change compact corpus pages without moving it.
        // Hash stable, ordered coordinates in chunks to keep warm scans inexpensive.
        crypto::Sha256 generation_hash;
        generation_hash.update(std::string_view{"fsus.public-snapshot-generation.v2"});
        std::array<std::uint8_t, 8 * 3> versions{};
        write_i64_le(versions.data(), tax_ep_rev);
        write_i64_le(versions.data() + 8, cfg_rev);
        write_i64_le(versions.data() + 16, pages_rev_sum);
        generation_hash.update(versions);
        constexpr std::size_t kCoordinateBytes = 20;
        std::array<std::uint8_t, kCoordinateBytes * 128> coordinates;
        std::size_t used = 0;
        for (const auto& article : snap->articles) {
            auto* at = coordinates.data() + used;
            write_i32_le(at, article.id);
            write_i64_le(at + 4, article.revision);
            write_i64_le(at + 12, article.published_generation);
            used += kCoordinateBytes;
            if (used == coordinates.size()) {
                generation_hash.update(coordinates);
                used = 0;
            }
        }
        generation_hash.update(std::span(coordinates).first(used));
        const auto identity = generation_hash.finalize();
        constexpr std::uint64_t kMaxSafeInteger = (1ULL << 53) - 1;
        snap->generation = static_cast<std::int64_t>(1 + (read_u64_le(identity.data()) % kMaxSafeInteger));
    }
    return input;
}

std::shared_ptr<const PublicSnapshot> Publications::assemble_snapshot(
    SnapshotBuildInput input, std::shared_ptr<const PublicSnapshot> prev_snap) {
    if (input.unchanged_mvcc_hit && prev_snap) {
        if (prev_snap->body_rows_read == 0 && prev_snap->body_bytes_read == 0) {
            lease_.require_current();
            return prev_snap;
        }
        // First warm refresh after a cold load: zero DB rows read, shallow-reuse all projections
        // while preserving prev_snap's immutable body_rows_read/body_bytes_read diagnostics!
        auto snap = std::make_shared<PublicSnapshot>();
        snap->generation = prev_snap->generation;
        snap->generation_header = prev_snap->generation_header;
        snap->base_url = prev_snap->base_url;
        snap->max_publication_id = prev_snap->max_publication_id;
        snap->pg_xip_snapshot = prev_snap->pg_xip_snapshot;
        snap->mvcc_fp = prev_snap->mvcc_fp;
        snap->article_has_category = prev_snap->article_has_category;
        snap->body_rows_read = 0;
        snap->body_bytes_read = 0;
        snap->articles = prev_snap->articles;
        snap->article_index_by_id = prev_snap->article_index_by_id;
        snap->article_literal_text = prev_snap->article_literal_text;
        snap->articles_by_category = prev_snap->articles_by_category;
        snap->articles_by_tag = prev_snap->articles_by_tag;
        snap->popular_article_order = prev_snap->popular_article_order;
        snap->categories = prev_snap->categories;
        snap->category_index_by_id = prev_snap->category_index_by_id;
        snap->tags = prev_snap->tags;
        snap->tag_counts = prev_snap->tag_counts;
        snap->tag_index_by_id = prev_snap->tag_index_by_id;
        snap->tag_index_by_name = prev_snap->tag_index_by_name;
        snap->published_media = prev_snap->published_media;
        snap->articles_with_published_media = prev_snap->articles_with_published_media;
        snap->public_article_media_frames = prev_snap->public_article_media_frames;
        snap->seo = prev_snap->seo;
        snap->compliance = prev_snap->compliance;
        snap->prewarmed_articles = prev_snap->prewarmed_articles;
        snap->cold_article_cache = prev_snap->cold_article_cache;
        snap->preencoded_neighbor_aeds = prev_snap->preencoded_neighbor_aeds;
        snap->preencoded_search_index_pages = prev_snap->preencoded_search_index_pages;
        snap->preencoded_home_10 = prev_snap->preencoded_home_10;
        snap->preencoded_home_20 = prev_snap->preencoded_home_20;
        snap->preencoded_archive_10 = prev_snap->preencoded_archive_10;
        snap->preencoded_archive_20 = prev_snap->preencoded_archive_20;
        snap->preencoded_home_10_pages = prev_snap->preencoded_home_10_pages;
        snap->preencoded_archive_10_pages = prev_snap->preencoded_archive_10_pages;
        snap->preencoded_home_20_pages = prev_snap->preencoded_home_20_pages;
        snap->preencoded_archive_20_pages = prev_snap->preencoded_archive_20_pages;
        snap->preencoded_categories_aeds = prev_snap->preencoded_categories_aeds;
        snap->preencoded_categories_gzip = prev_snap->preencoded_categories_gzip;
        snap->preencoded_tags_aeds = prev_snap->preencoded_tags_aeds;
        snap->preencoded_tags_gzip = prev_snap->preencoded_tags_gzip;
        snap->preencoded_category_metadata = prev_snap->preencoded_category_metadata;
        snap->preencoded_tag_metadata = prev_snap->preencoded_tag_metadata;
        snap->preencoded_category_10_pages = prev_snap->preencoded_category_10_pages;
        snap->preencoded_tag_10_pages = prev_snap->preencoded_tag_10_pages;
        snap->preencoded_seo_aeds = prev_snap->preencoded_seo_aeds;
        snap->preencoded_compliance_aeds = prev_snap->preencoded_compliance_aeds;
        snap->preencoded_rss = prev_snap->preencoded_rss;
        snap->preencoded_atom = prev_snap->preencoded_atom;
        snap->preencoded_feed_json_blob = prev_snap->preencoded_feed_json_blob;
        snap->sitemap = prev_snap->sitemap;
        snap->preencoded_robots_txt = prev_snap->preencoded_robots_txt;
        snap->preencoded_manifest_json = prev_snap->preencoded_manifest_json;
        snap->web_template_html = prev_snap->web_template_html;
        snap->article_sfc = prev_snap->article_sfc;
        snap->article_sfc_chrome_meta = prev_snap->article_sfc_chrome_meta;
        snap->index_shell_chrome_meta = prev_snap->index_shell_chrome_meta;
        snap->appearance_active = prev_snap->appearance_active;
        snap->preencoded_index_shell_html = prev_snap->preencoded_index_shell_html;
        snap->preencoded_index_shell_gzip = prev_snap->preencoded_index_shell_gzip;
        snap->preencoded_index_shell_en_html = prev_snap->preencoded_index_shell_en_html;
        snap->preencoded_index_shell_en_gzip = prev_snap->preencoded_index_shell_en_gzip;
        snap->preencoded_public_index = prev_snap->preencoded_public_index;
        snap->preencoded_public_index_en = prev_snap->preencoded_public_index_en;
        snap->preencoded_admin_shell_html = prev_snap->preencoded_admin_shell_html;
        snap->preencoded_admin_shell_gzip = prev_snap->preencoded_admin_shell_gzip;
        snap->site_pages = prev_snap->site_pages;
        snap->site_pages_dir_sig = prev_snap->site_pages_dir_sig;
        snap->search_engine.build_incremental(
            snap->generation,
            snap->articles,
            &prev_snap->search_engine,
            caps_.local_search_corpus,
            caps_.wide_search_corpus,
            32 * 1024 * 1024,
            caps_.snapshot_search_workers);
        lease_.require_current();
        store_snapshot(snap, current_hot());
        return snap;
    }
    auto& snap = input.snapshot;
    auto& db_pages = input.db_pages;
    std::vector<std::uint32_t> reused_prev_slot(snap->articles.size(), std::numeric_limits<std::uint32_t>::max());
    // Finish fresh summaries in parallel across CPU cores after returning the database lease.
    {
        auto pending_summaries = std::move(input.pending_summaries);
        if (pending_summaries.size() >= 16) {
            sys::run_bounded_cpu_batch(pending_summaries.size(), caps_.snapshot_prewarm_workers, [&](std::size_t idx) {
                auto& [slot, text] = pending_summaries[idx];
                text->summary = markdown::extract_summary(text->body_markdown);
                snap->articles[slot].revision_text = std::move(text);
            });
        } else {
            for (auto& [slot, text] : pending_summaries) {
                text->summary = markdown::extract_summary(text->body_markdown);
                snap->articles[slot].revision_text = std::move(text);
            }
        }
    }
    for (const auto& [slot, previous_slot] : input.reused_revisions) {
        snap->articles[slot].revision_text = prev_snap->articles[previous_slot].revision_text;
        reused_prev_slot[slot] = static_cast<std::uint32_t>(previous_slot);
    }
    snap->generation_header = std::to_string(snap->generation);
    {
        auto raw_cats = std::move(input.raw_cats);
        auto raw_tags = std::move(input.raw_tags);

        auto& article_index = snap->article_index_by_id;
        std::vector<std::size_t> tag_offsets;
        std::unique_ptr<std::int32_t[]> grouped_tags;
        const bool has_tag_edges = !input.tag_edges.empty();
        if (has_tag_edges) {
            // Resolve the visible article only once per edge and replace its ID with its slot.
            auto edges = std::move(input.tag_edges);
            std::size_t visible_edges = 0;
            for (const auto edge : edges) {
                const auto id = std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(edge >> 32));
                const auto article = article_index.find(id);
                if (article == article_index.end()) continue;
                if (tag_offsets.empty()) tag_offsets.resize(snap->articles.size() + 1);
                const auto slot = article->second;
                edges[visible_edges++] = (static_cast<std::uint64_t>(slot) << 32) | static_cast<std::uint32_t>(edge);
                ++tag_offsets[slot];
            }
            if (visible_edges != 0) {
                // Each prefix sum is initially a slot's end. Scattering backward
                // fills every position and converts the ends to slot starts.
                std::partial_sum(tag_offsets.begin(), tag_offsets.end(), tag_offsets.begin());
                grouped_tags = std::make_unique_for_overwrite<std::int32_t[]>(visible_edges);
                for (const auto edge : std::span(edges).first(visible_edges)) {
                    const auto slot = static_cast<std::size_t>(edge >> 32);
                    grouped_tags[--tag_offsets[slot]] = std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(edge));
                }
            }
        }

        snap->articles_by_category.reserve(raw_cats.size());
        snap->articles_by_tag.reserve(raw_tags.size());
        snap->category_index_by_id.reserve(raw_cats.size());
        snap->tag_index_by_id.reserve(raw_tags.size());
        std::int32_t max_cat_id = -1;
        for (const auto& c : raw_cats) {
            if (c.id >= 0 && c.id > max_cat_id) max_cat_id = c.id;
        }
        std::int32_t max_tag_id = -1;
        for (const auto& t : raw_tags) {
            if (t.id >= 0 && t.id > max_tag_id) max_tag_id = t.id;
        }
        constexpr std::int32_t kMaxDenseTaxonomyId = 16'384;
        std::vector<std::uint32_t> cat_lut;
        FlatIntMap<std::int32_t, std::uint32_t> category_rows;
        if (max_cat_id >= 0 && max_cat_id <= kMaxDenseTaxonomyId) {
            cat_lut.assign(static_cast<std::size_t>(max_cat_id) + 1, std::numeric_limits<std::uint32_t>::max());
            for (std::size_t i = 0; i < raw_cats.size(); ++i) {
                if (raw_cats[i].id >= 0) cat_lut[static_cast<std::size_t>(raw_cats[i].id)] = static_cast<std::uint32_t>(i);
            }
        } else {
            category_rows.reserve(raw_cats.size());
            for (std::size_t i = 0; i < raw_cats.size(); ++i) {
                category_rows.emplace(raw_cats[i].id, static_cast<std::uint32_t>(i));
            }
        }
        std::vector<std::uint32_t> tag_lut;
        FlatIntMap<std::int32_t, std::uint32_t> tag_rows;
        if (max_tag_id >= 0 && max_tag_id <= kMaxDenseTaxonomyId) {
            tag_lut.assign(static_cast<std::size_t>(max_tag_id) + 1, std::numeric_limits<std::uint32_t>::max());
            for (std::size_t i = 0; i < raw_tags.size(); ++i) {
                if (raw_tags[i].id >= 0) tag_lut[static_cast<std::size_t>(raw_tags[i].id)] = static_cast<std::uint32_t>(i);
            }
        } else {
            tag_rows.reserve(raw_tags.size());
            for (std::size_t i = 0; i < raw_tags.size(); ++i) {
                tag_rows.emplace(raw_tags[i].id, static_cast<std::uint32_t>(i));
            }
        }
        const auto find_cat_idx = [&](std::int32_t id) noexcept -> std::uint32_t {
            if (!cat_lut.empty()) {
                return (id >= 0 && static_cast<std::size_t>(id) < cat_lut.size())
                    ? cat_lut[static_cast<std::size_t>(id)]
                    : std::numeric_limits<std::uint32_t>::max();
            }
            auto it = category_rows.find(id);
            return it != category_rows.end() ? it->second : std::numeric_limits<std::uint32_t>::max();
        };
        const auto find_tag_idx = [&](std::int32_t id) noexcept -> std::uint32_t {
            if (!tag_lut.empty()) {
                return (id >= 0 && static_cast<std::size_t>(id) < tag_lut.size())
                    ? tag_lut[static_cast<std::size_t>(id)]
                    : std::numeric_limits<std::uint32_t>::max();
            }
            auto it = tag_rows.find(id);
            return it != tag_rows.end() ? it->second : std::numeric_limits<std::uint32_t>::max();
        };

        bool all_same_slots = prev_snap &&
            snap->articles.size() == prev_snap->articles.size() &&
            input.reused_revisions.size() == snap->articles.size();
        if (all_same_slots) {
            for (std::size_t i = 0; i < snap->articles.size(); ++i) {
                if (reused_prev_slot[i] != i) { all_same_slots = false; break; }
            }
        }
        const bool same_tag_catalog = input.reuse_retained_tags && prev_snap &&
            raw_tags.size() == prev_snap->tags.size() &&
            std::ranges::equal(raw_tags, prev_snap->tags, [](const auto& a, const auto& b) {
                return a.id == b.id && a.name == b.name;
            });
        const bool same_cat_catalog = input.reuse_retained_categories && prev_snap &&
            raw_cats.size() == prev_snap->categories.size() &&
            std::ranges::equal(raw_cats, prev_snap->categories, [](const auto& a, const auto& b) {
                return a.id == b.id && a.name == b.name;
            });
        const bool reuse_tag_postings = all_same_slots && same_tag_catalog;
        const bool reuse_cat_postings = all_same_slots && same_cat_catalog;

        std::vector<std::vector<std::uint32_t>> cat_postings;
        std::vector<std::vector<std::uint32_t>> tag_postings;
        if (!reuse_cat_postings) {
            cat_postings.resize(raw_cats.size());
            if (prev_snap && prev_snap->categories.size() == raw_cats.size()) {
                for (std::size_t i = 0; i < raw_cats.size(); ++i) {
                    if (prev_snap->categories[i].article_count > 0) {
                        cat_postings[i].reserve(static_cast<std::size_t>(prev_snap->categories[i].article_count) + 4);
                    }
                }
            }
        }
        if (!reuse_tag_postings) {
            tag_postings.resize(raw_tags.size());
            if (prev_snap && prev_snap->tag_counts.size() == raw_tags.size()) {
                for (std::size_t i = 0; i < raw_tags.size(); ++i) {
                    if (prev_snap->tag_counts[i] > 0) {
                        tag_postings[i].reserve(static_cast<std::size_t>(prev_snap->tag_counts[i]) + 4);
                    }
                }
            }
        }

        snap->article_literal_text.reserve(snap->articles.size());
        for (std::size_t row_i = 0; row_i < snap->articles.size(); ++row_i) {
            auto& rec = snap->articles[row_i];
            const auto pos_idx = static_cast<std::uint32_t>(row_i);
            snap->article_literal_text.push_back({rec.title(), rec.summary()});
            if (reuse_cat_postings) {
                rec.category_name = prev_snap->articles[row_i].category_name;
            } else if (snap->article_has_category[row_i]) {
                const std::uint32_t cidx = find_cat_idx(rec.category_id);
                if (cidx != std::numeric_limits<std::uint32_t>::max()) {
                    rec.category_name = raw_cats[cidx].name;
                    if (rec.category_id > 0) cat_postings[cidx].push_back(pos_idx);
                } else if (rec.category_id > 0) {
                    snap->articles_by_category[rec.category_id].push_back(pos_idx);
                }
            } else if (rec.category_id > 0) {
                snap->articles_by_category[rec.category_id].push_back(pos_idx);
            }
            if (input.reuse_retained_tags && reused_prev_slot[row_i] != std::numeric_limits<std::uint32_t>::max()) {
                const auto& prev_tags = prev_snap->articles[reused_prev_slot[row_i]].tags;
                if (!prev_tags.empty()) {
                    if (same_tag_catalog) [[likely]] {
                        rec.tags = prev_tags;
                        if (!reuse_tag_postings) {
                            for (const auto& pt : prev_tags) {
                                const std::uint32_t tidx = find_tag_idx(pt.id);
                                if (tidx != std::numeric_limits<std::uint32_t>::max()) {
                                    tag_postings[tidx].push_back(pos_idx);
                                }
                            }
                        }
                    } else {
                        rec.tags.reserve(prev_tags.size());
                        for (const auto& pt : prev_tags) {
                            const std::uint32_t tidx = find_tag_idx(pt.id);
                            if (tidx != std::numeric_limits<std::uint32_t>::max()) {
                                const auto& t = raw_tags[tidx];
                                rec.tags.push_back({t.id, t.name});
                                tag_postings[tidx].push_back(pos_idx);
                            }
                        }
                    }
                }
            } else if (!tag_offsets.empty() && tag_offsets[row_i] != tag_offsets[row_i + 1]) {
                const auto start = tag_offsets[row_i];
                const auto ids = std::span(grouped_tags.get() + start, tag_offsets[row_i + 1] - start);
                std::ranges::sort(ids);
                rec.tags.reserve(ids.size());
                for (const auto id : ids) {
                    const std::uint32_t tidx = find_tag_idx(id);
                    if (tidx != std::numeric_limits<std::uint32_t>::max()) {
                        const auto& t = raw_tags[tidx];
                        rec.tags.push_back({t.id, t.name});
                        tag_postings[tidx].push_back(pos_idx);
                    }
                }
            }
            if (auto media = input.media_by_article.find(rec.id); media != input.media_by_article.end()) {
                auto& rows = media->second;
                std::ranges::sort(rows, {}, &SnapshotBuildInput::RawMediaRow::ordinal);
                auto w = wire::Writer::for_aeds_frame();
                w.i32(rec.id).i64(rec.published_generation).i32(static_cast<std::int32_t>(rows.size()));
                for (const auto& row : rows) {
                    w.fixed_bytes(row.digest).i32(row.format).i32(row.length).i32(row.width).i32(row.height);
                }
                snap->public_article_media_frames.emplace(rec.id,
                    wire::Aeds::seal_writer(std::move(w), wire::FrameType::PublicArticleMedia));
            }
        }
        input.media_by_article.clear();

        snap->categories.reserve(raw_cats.size());
        if (reuse_cat_postings) {
            snap->articles_by_category = prev_snap->articles_by_category;
            for (std::size_t i = 0; i < raw_cats.size(); ++i) {
                auto& cr = raw_cats[i];
                snap->category_index_by_id[cr.id] = snap->categories.size();
                snap->categories.push_back(contracts::CategoryItem{
                    cr.id, std::move(cr.name), std::move(cr.desc), prev_snap->categories[i].article_count
                });
            }
        } else {
            for (std::size_t i = 0; i < raw_cats.size(); ++i) {
                auto& cr = raw_cats[i];
                std::int32_t cnt = 0;
                if (!cat_postings[i].empty()) {
                    cnt = static_cast<std::int32_t>(cat_postings[i].size());
                    auto [it, inserted] = snap->articles_by_category.emplace(cr.id, std::move(cat_postings[i]));
                    if (!inserted) {
                        it->second.insert(it->second.end(), cat_postings[i].begin(), cat_postings[i].end());
                        cnt = static_cast<std::int32_t>(it->second.size());
                    }
                } else if (auto it = snap->articles_by_category.find(cr.id); it != snap->articles_by_category.end()) {
                    cnt = static_cast<std::int32_t>(it->second.size());
                }
                snap->category_index_by_id[cr.id] = snap->categories.size();
                snap->categories.push_back(contracts::CategoryItem{
                    cr.id, std::move(cr.name), std::move(cr.desc), cnt
                });
            }
        }
        snap->tags.reserve(raw_tags.size());
        snap->tag_counts.reserve(raw_tags.size());
        if (reuse_tag_postings) {
            snap->articles_by_tag = prev_snap->articles_by_tag;
            snap->tag_counts = prev_snap->tag_counts;
            for (std::size_t i = 0; i < raw_tags.size(); ++i) {
                auto& tr = raw_tags[i];
                std::size_t idx = snap->tags.size();
                snap->tag_index_by_id[tr.id] = idx;
                snap->tag_index_by_name[tr.name] = idx;
                snap->tags.push_back(contracts::TagItem{tr.id, std::move(tr.name), std::move(tr.desc)});
            }
        } else {
            for (std::size_t i = 0; i < raw_tags.size(); ++i) {
                auto& tr = raw_tags[i];
                const std::int32_t cnt = static_cast<std::int32_t>(tag_postings[i].size());
                if (!tag_postings[i].empty()) {
                    snap->articles_by_tag.emplace(tr.id, std::move(tag_postings[i]));
                }
                std::size_t idx = snap->tags.size();
                snap->tag_index_by_id[tr.id] = idx;
                snap->tag_index_by_name[tr.name] = idx;
                snap->tags.push_back(contracts::TagItem{tr.id, std::move(tr.name), std::move(tr.desc)});
                snap->tag_counts.push_back(cnt);
            }
        }
    }

    const std::string default_base = std::format("{}://{}", "http", "localhost");
    const std::string base = snap->seo.base_url.empty() ? default_base : snap->seo.base_url;
    snap->base_url = base;
    snap->web_template_html = load_web_template_html_cached();
    snap->article_sfc = article_sfc_;
    if (snap->article_sfc) snap->article_sfc_chrome_meta = public_chrome_meta(snap->seo, snap->compliance);
    snap->appearance_active = caps_.appearance_activation;

    // Cgroup-adaptive ColdArticleCache byte cap (min 8 MiB, max 96 MiB, <= 12.5% container RAM)
    std::uint64_t avail_mem = cached_available_memory_bytes();
    std::size_t cold_cap = static_cast<std::size_t>(
        std::clamp<std::uint64_t>(avail_mem / 8ULL, 8ULL * 1024ULL * 1024ULL, 96ULL * 1024ULL * 1024ULL));
    snap->cold_article_cache = std::make_shared<ColdArticleCache>(cold_cap);

    // The default SFC window is a subset of the existing snapshot prewarm.
    const std::size_t prewarm_n = std::min<std::size_t>(PublicSnapshot::kArticlePrewarmLimit, snap->articles.size());
    std::optional<std::size_t> extra_sfc;
    if (snap->article_sfc && snap->article_sfc->article_id) {
        const auto it = snap->article_index_by_id.find(*snap->article_sfc->article_id);
        if (it != snap->article_index_by_id.end() && it->second >= prewarm_n) extra_sfc = it->second;
    }
    // Compare shared metadata once, then have each worker fill only its own result slots.
    // Any SEO metadata consumed by render_v2_shell_html can change the
    // prewarmed HTML independently of the article's publication revision.
    auto shell_seo = [](const contracts::PublicSeoSettings& s) {
        return std::tie(s.title, s.description, s.author, s.theme_color, s.og_image,
                        s.favicon_svg_url, s.favicon_ico_url, s.favicon_png_url, s.apple_touch_icon_url);
    };
    const bool can_reuse = prev_snap && prev_snap->article_sfc == snap->article_sfc &&
        prev_snap->web_template_html == snap->web_template_html &&
        prev_snap->appearance_active == snap->appearance_active &&
        shell_seo(prev_snap->seo) == shell_seo(snap->seo);
    const bool can_reuse_same_base = can_reuse && prev_snap->base_url == base;
    const bool same_article_chrome = prev_snap && prev_snap->article_sfc_chrome_meta == snap->article_sfc_chrome_meta;
    const PublicSnapshot& source = *snap;
    auto prepare_article = [&](std::size_t i) -> std::shared_ptr<const PublishedArticleArtifact> {
        const auto& a = source.articles[i];
        const bool has_pm = source.articles_with_published_media.contains(a.id);
        const bool has_cov = has_pm || !a.cover_url.empty();
        const auto* sfc = source.article_sfc.get();
        const bool use_sfc = sfc && (sfc->article_id ? *sfc->article_id == a.id : i < kArticleSfcPrewarmLimit);
        const bool reuse_chrome = !use_sfc || same_article_chrome;
        const bool include_neighbors = use_sfc && sfc->has_neighbor_slot;
        const auto neighbors = include_neighbors ? article_sfc_neighbors(source.articles, i) : ArticleSfcNeighbors{};
        const auto same_neighbors = [&](std::size_t previous_index) {
            return !include_neighbors || neighbors == article_sfc_neighbors(prev_snap->articles, previous_index);
        };
        // A shared revision owner proves that the title, summary, and body match.
        if (can_reuse_same_base && reuse_chrome) [[likely]] {
            const std::uint32_t prev_slot = reused_prev_slot[i];
            if (prev_slot != std::numeric_limits<std::uint32_t>::max()) [[likely]] {
                const auto& previous = prev_snap->articles[prev_slot];
                if (auto pit = prev_snap->prewarmed_articles.find(a.id);
                    pit != prev_snap->prewarmed_articles.end() && pit->second &&
                    pit->second->has_cover == has_cov && pit->second->sfc_requested == use_sfc &&
                    article_artifact_meta_equal_except_views(a, previous) && same_neighbors(prev_slot)) [[likely]] {
                    if (a.views == previous.views) return pit->second;
                    const auto& artifact = *pit->second;
                    if (artifact.detail_aeds.size() >= kLargeArticleDetailGzipBytes &&
                        artifact.detail_aeds.size() <= kMaximumPrecompressedBytes &&
                        !artifact.detail_aeds_gzip.empty() && a.body_html == previous.body_html) {
                        return refresh_article_artifact_views(artifact, a, source.seo.title, base);
                    }
                }
            }
        }
        const auto fp = compute_article_artifact_metadata_fingerprint(a, source.seo.title, base);
        if (can_reuse && reuse_chrome) {
            if (auto pit = prev_snap->prewarmed_articles.find(a.id);
                pit != prev_snap->prewarmed_articles.end() && pit->second &&
                pit->second->fingerprint == fp && pit->second->has_cover == has_cov && pit->second->sfc_requested == use_sfc) {
                const auto previous = prev_snap->article_index_by_id.find(a.id);
                if (previous != prev_snap->article_index_by_id.end()) {
                    const auto& old = prev_snap->articles[previous->second];
                    if (same_neighbors(previous->second) &&
                        (a.revision_text == old.revision_text || a.body_markdown() == old.body_markdown())) {
                        return pit->second;
                    }
                }
            }
        }
        return render_article_artifact(
            source.generation, a, has_pm, source.appearance_active, source.seo, base, source.web_template_html,
            fp, use_sfc ? sfc : nullptr, std::nullopt, neighbors, source.article_sfc_chrome_meta);
    };

    // Fast inline reuse pre-pass avoids waking worker threads when warm rebuilds reuse prewarmed artifacts verbatim.
    std::vector<std::shared_ptr<const PublishedArticleArtifact>> ready(prewarm_n);
    std::vector<std::size_t> prewarm_misses;
    if (can_reuse_same_base && prewarm_n > 0) {
        for (std::size_t i = 0; i < prewarm_n; ++i) {
            const auto& a = source.articles[i];
            const auto* sfc = source.article_sfc.get();
            const bool use_sfc = sfc && (sfc->article_id ? *sfc->article_id == a.id : i < kArticleSfcPrewarmLimit);
            const std::uint32_t prev_slot = reused_prev_slot[i];
            if ((!use_sfc || same_article_chrome) && prev_slot != std::numeric_limits<std::uint32_t>::max()) [[likely]] {
                const bool has_pm = source.articles_with_published_media.contains(a.id);
                const bool has_cov = has_pm || !a.cover_url.empty();
                const bool include_neighbors = use_sfc && sfc->has_neighbor_slot;
                if (auto pit = prev_snap->prewarmed_articles.find(a.id);
                    pit != prev_snap->prewarmed_articles.end() && pit->second &&
                    pit->second->has_cover == has_cov && pit->second->sfc_requested == use_sfc &&
                    article_artifact_meta_equal(a, prev_snap->articles[prev_slot]) &&
                    (!include_neighbors ||
                     article_sfc_neighbors(source.articles, i) == article_sfc_neighbors(prev_snap->articles, prev_slot))) [[likely]] {
                    ready[i] = pit->second;
                    continue;
                }
            }
            prewarm_misses.push_back(i);
        }
    }

    // Popular listings and the initial hot projection use the same descending (views, id) order.
    {
        const auto rank_key = [](const contracts::PublishedArticleRecord& article) noexcept {
            return (static_cast<std::uint64_t>(static_cast<std::uint32_t>(article.views) ^ 0x80000000u) << 32) |
                   (static_cast<std::uint32_t>(article.id) ^ 0x80000000u);
        };
        const auto higher_rank = [](const auto& a, const auto& b) noexcept { return a.first > b.first; };
        const std::size_t n = snap->articles.size();
        // Small lists favor the packed full sort. Limit partial work before a dense fallback.
        constexpr std::size_t kMaxSparseRanks = 128;
        const std::size_t sparse_limit = n >= 1'024 ? std::min(n / 32, kMaxSparseRanks) : 0;
        const std::uint32_t slot_shift = sparse_limit > 0 && prev_snap &&
            prev_snap->articles.size() == n - 1 ? 1u : 0u;
        struct Rank {
            std::uint64_t key;
            std::uint32_t slot;
        };
        // Only the written prefix participates in the merge. A dense fallback
        // needs no separate scratch allocation.
        std::array<Rank, kMaxSparseRanks> sparse_ranks;
        std::size_t sparse_count = 0;
        bool can_reuse_order = prev_snap && prev_snap->articles.size() == n - slot_shift &&
            prev_snap->popular_article_order.size() == prev_snap->articles.size();
        if (can_reuse_order) {
            // A new publication can prepend one article to the chronological order.
            // Compare every remaining ID before translating prior slots by one.
            if (slot_shift != 0) {
                sparse_ranks[sparse_count++] = {rank_key(snap->articles.front()), 0u};
            }
            for (std::size_t i = slot_shift; i < n; ++i) {
                const auto& current = snap->articles[i];
                const auto& previous = prev_snap->articles[i - slot_shift];
                if (current.id != previous.id) {
                    can_reuse_order = false;
                    break;
                }
                if (current.views == previous.views) continue;
                if (sparse_count == sparse_limit) {
                    can_reuse_order = false;
                    break;
                }
                sparse_ranks[sparse_count++] = {rank_key(current), static_cast<std::uint32_t>(i)};
            }
        }
        if (can_reuse_order && sparse_count == 0) [[likely]] {
            snap->popular_article_order = prev_snap->popular_article_order;
        } else if (can_reuse_order) {
            // The previous order still sorts every unchanged key.
            auto ranks = std::span(sparse_ranks).first(sparse_count);
            std::ranges::sort(ranks, std::greater{}, &Rank::key);
            snap->popular_article_order.resize(n);
            auto out = snap->popular_article_order.begin();
            auto changed = ranks.begin();
            for (const auto old_slot : prev_snap->popular_article_order) {
                const auto slot = old_slot + slot_shift;
                const auto& current = snap->articles[slot];
                if (current.views != prev_snap->articles[old_slot].views) continue;
                const auto key = rank_key(current);
                while (changed != ranks.end() && changed->key > key) {
                    *out++ = changed->slot;
                    ++changed;
                }
                *out++ = slot;
            }
            for (; changed != ranks.end(); ++changed) *out++ = changed->slot;
        } else {
            std::vector<std::pair<std::uint64_t, std::uint32_t>> sort_keys;
            sort_keys.reserve(n);
            for (std::size_t i = 0; i < n; ++i) {
                sort_keys.emplace_back(rank_key(snap->articles[i]), static_cast<std::uint32_t>(i));
            }
            std::sort(sort_keys.begin(), sort_keys.end(), higher_rank);
            snap->popular_article_order.resize(n);
            for (std::size_t i = 0; i < n; ++i) snap->popular_article_order[i] = sort_keys[i].second;
        }
    }

    static constexpr std::array<std::string_view, 4> kKnownSlugs = {"about", "privacy", "guidelines", "copyright"};
    static constexpr std::string_view kUnconfiguredSitePageMd = "\xe9\xa1\xb5\xe9\x9d\xa2\xe5\x86\x85\xe5\xae\xb9\xe6\xad\xa3\xe5\x9c\xa8\xe5\x87\x86\xe5\xa4\x87\xe4\xb8\xad\xef\xbc\x8c\xe8\xaf\xb7\xe7\xa8\x8d\xe5\x90\x8e\xe5\x86\x8d\xe8\xaf\x95\xe3\x80\x82";
    const auto site_pages_input_sha = [&] {
        crypto::Sha384 sp_hash;
        auto feed_u64 = [&](std::uint64_t v) { std::uint8_t b[8]; write_u64_le(b, v); sp_hash.update(b); };
        for (auto slug : kKnownSlugs) {
            sp_hash.update(slug);
            std::string s_slug(slug);
            if (auto it = db_pages.find(s_slug); it != db_pages.end()) {
                feed_u64(1);
                feed_u64(static_cast<std::uint64_t>(it->second.first));
                feed_u64(it->second.second.size());
                sp_hash.update(it->second.second);
            } else if (!caps_.site_pages_dir.empty()) {
                const auto st = sys::stat_path(caps_.site_pages_dir + "/" + s_slug + ".md");
                if (st.exists && st.is_regular) {
                    feed_u64(2);
                    feed_u64(st.size);
                    feed_u64(static_cast<std::uint64_t>(st.mtime_unix_ms));
                    feed_u64(st.inode);
                } else {
                    feed_u64(0);
                }
            } else {
                feed_u64(0);
            }
        }
        return sp_hash.finalize();
    }();

    const auto* prev_site_pages = prev_snap ? prev_snap->site_pages.get() : nullptr;
    if (can_reuse_same_base && prev_site_pages && !prev_site_pages->aeds_by_slug.empty() &&
        prev_site_pages->input_sha == site_pages_input_sha) [[likely]] {
        snap->site_pages = prev_snap->site_pages;
    } else {
        auto pages = std::make_shared<SitePagesProjection>();
        pages->input_sha = site_pages_input_sha;
        auto site_page_title = [](std::string_view slug, bool english) -> std::string_view {
            if (slug == "about") return english ? "About" : "\xe5\x85\xb3\xe4\xba\x8e";
            if (slug == "privacy") return english ? "Privacy" : "\xe9\x9a\x90\xe7\xa7\x81";
            if (slug == "guidelines") return english ? "Guidelines" : "\xe7\xa4\xbe\xe5\x8c\xba\xe8\xa7\x84\xe8\x8c\x83";
            return english ? "Copyright" : "\xe7\x89\x88\xe6\x9d\x83";
        };
        std::optional<sys::DirFd> site_pages_dir_fd;
        if (!caps_.site_pages_dir.empty()) {
            site_pages_dir_fd = sys::DirFd::try_open_dir(caps_.site_pages_dir, false);
        }
        for (auto slug : kKnownSlugs) {
            std::string s_slug(slug);
            std::string md_content;
            bool configured = false;
            if (auto it = db_pages.find(s_slug); it != db_pages.end()) {
                md_content = it->second.second;
                configured = true;
                auto raw = contracts::encode_page_content_frame(slug, it->second.first, 0, md_content);
                pages->aeds_by_slug[s_slug] = make_precompressed(std::move(raw));
            } else if (site_pages_dir_fd) {
                if (auto f = site_pages_dir_fd->try_open_readonly_no_follow(s_slug + ".md")) {
                    try {
                        auto bytes = f->read_all(wire::limits::PageContentBytes);
                        md_content.assign(reinterpret_cast<const char*>(bytes.data()), bytes.size());
                        configured = true;
                        auto raw = contracts::encode_page_content_frame(slug, 1, 0, md_content);
                        pages->aeds_by_slug[s_slug] = make_precompressed(std::move(raw));
                    } catch (...) {}
                }
            }
            if (!configured) {
                md_content = std::string(kUnconfiguredSitePageMd);
                auto raw = contracts::encode_page_content_frame(slug, 0, 0, md_content);
                pages->aeds_by_slug[s_slug] = make_precompressed(std::move(raw));
            }
            pages->configured_by_slug[s_slug] = configured;
            const std::string rendered_md = markdown::render_safe_html(md_content);
            const std::string_view state_str = configured ? "published" : "unconfigured";
            const std::string pub_path = "/" + s_slug;
            auto build_site_page_html = [&](bool english) {
                std::string_view t = site_page_title(slug, english);
                std::string content = std::format(
                    "<div class=\"public-initial\"><main id=\"page-content\" tabindex=\"-1\" data-fsus-public-content data-content-flow=\"content-driven\">"
                    "<article class=\"reading-column editorial-page article-body\" data-fsus-surface=\"reading\" data-site-page=\"{}\" data-state=\"{}\">"
                    "<header class=\"editorial-rule\"><h1>{}</h1></header>"
                    "<div class=\"blog-markdown\" data-site-page-body lang=\"zh-CN\">{}</div></article></main></div>",
                    slug, state_str, xml_escape(t), rendered_md);
                return make_precompressed(to_bytes(render_v2_shell_html(
                    snap->web_template_html, snap->appearance_active, snap->seo, base, content, t, {},
                    english ? "en" : "zh-CN", false, !configured, pub_path)));
            };
            pages->html_by_slug[s_slug] = build_site_page_html(false);
            pages->en_html_by_slug[s_slug] = build_site_page_html(true);
        }
        snap->site_pages = std::move(pages);
    }

    const bool same_seo = prev_snap && seo_settings_equal(prev_snap->seo, snap->seo);
    const bool same_compliance = prev_snap && compliance_settings_equal(prev_snap->compliance, snap->compliance);
    auto prev_hot = prev_snap ? current_hot() : std::shared_ptr<const HotArticlesProjection>{};
    std::shared_ptr<HotArticlesProjection> hot_proj;

    // 4 strictly disjoint projection builders (immutable shared inputs, disjoint snapshot outputs).
    auto run_stage_prewarm = [&](std::size_t prewarm_workers) {
        if (can_reuse_same_base && prewarm_n > 0) {
            if (prewarm_misses.size() >= 4 && prewarm_workers != 1) {
                sys::run_heavy_cpu_batch(prewarm_misses.size(), prewarm_workers,
                    [&](std::size_t idx) { ready[prewarm_misses[idx]] = prepare_article(prewarm_misses[idx]); });
            } else {
                for (const auto idx : prewarm_misses) ready[idx] = prepare_article(idx);
            }
        } else if (prewarm_n > 0) {
            if (prewarm_n >= 4 && prewarm_workers != 1) {
                sys::run_heavy_cpu_batch(prewarm_n, prewarm_workers,
                    [&](std::size_t i) { ready[i] = prepare_article(i); });
            } else {
                for (std::size_t i = 0; i < prewarm_n; ++i) ready[i] = prepare_article(i);
            }
        }
        snap->prewarmed_articles.reserve(prewarm_n + (extra_sfc.has_value() ? 1 : 0));
        for (std::size_t i = 0; i < prewarm_n; ++i) {
            snap->prewarmed_articles.emplace(source.articles[i].id, std::move(ready[i]));
        }
        if (extra_sfc) {
            snap->prewarmed_articles.emplace(source.articles[*extra_sfc].id, prepare_article(*extra_sfc));
        }
        if (prev_snap && prev_snap->cold_article_cache && snap->prewarmed_articles.size() < source.articles.size()) {
            snap->cold_article_cache->reuse_artifacts_from(*prev_snap->cold_article_cache,
                [&](std::int32_t id, ArticleArtifactFormat format, const PublishedArticleArtifact& artifact) {
                    if (format == ArticleArtifactFormat::Html && !can_reuse_same_base) return false;
                    const auto slot = snap->article_index_by_id.find(id);
                    if (slot == snap->article_index_by_id.end() || snap->prewarmed_articles.contains(id)) return false;
                    const auto previous_slot = reused_prev_slot[slot->second];
                    if (previous_slot == std::numeric_limits<std::uint32_t>::max()) return false;
                    // The manifest already proved the article ID, revision, publication ID, and shared text.
                    const auto& article = snap->articles[slot->second];
                    const auto& previous = prev_snap->articles[previous_slot];
                    const bool has_cover = snap->articles_with_published_media.contains(id) || !article.cover_url.empty();
                    if (artifact.has_cover != has_cover) return false;
                    // The binary detail includes live article metadata independently of the page shell.
                    if (format == ArticleArtifactFormat::Aeds) {
                        return article_artifact_meta_equal(article, previous);
                    }
                    return article.published_at_ms == previous.published_at_ms &&
                           article.body_html == previous.body_html && article.cover_url == previous.cover_url;
                });
        }
    };

    auto run_stage_lists_and_hot = [&]() {
        // Pre-encode hottest listing pages (Home10, Home20, Archive10, Archive20)
        // Reuse verbatim when total count, cursor generation (if paginated), and every list-encoded article field match prev_snap.
        auto list_range_same = [&](std::size_t start, std::size_t take) -> bool {
            if (!prev_snap || prev_snap->articles.size() != snap->articles.size()) return false;
            if (start > snap->articles.size() || take > snap->articles.size() - start) return false;
            if (start + take < snap->articles.size() && prev_snap->generation != snap->generation) return false;
            for (std::size_t i = 0; i < take; ++i) {
                const std::size_t idx = start + i;
                const auto& a = snap->articles[idx];
                const auto& p = prev_snap->articles[idx];
                if (a.id != p.id || a.views != p.views || a.created_at_ms != p.created_at_ms ||
                    a.category_id != p.category_id || a.scheduled_at_ms != p.scheduled_at_ms ||
                    a.published_at_ms != p.published_at_ms || a.revision != p.revision ||
                    a.revision_no != p.revision_no || a.published_generation != p.published_generation ||
                    a.publication_no != p.publication_no) {
                    return false;
                }
                if (a.category_id > 0 && a.category_name != p.category_name) return false;
                if (a.tags.size() != p.tags.size()) return false;
                for (std::size_t t = 0; t < a.tags.size(); ++t) {
                    if (a.tags[t].id != p.tags[t].id || a.tags[t].name != p.tags[t].name) return false;
                }
                if (reused_prev_slot[idx] != idx && (a.title() != p.title() || a.summary() != p.summary())) {
                    return false;
                }
            }
            return true;
        };
        auto list_prefix_same = [&](std::size_t take) -> bool { return list_range_same(0, take); };
        const bool same_top_10 = list_prefix_same(std::min<std::size_t>(10, snap->articles.size()));
        const bool same_top_20 = same_top_10 && list_prefix_same(std::min<std::size_t>(20, snap->articles.size()));
        auto preencode_list_slice = [&](std::string_view scope_tag, std::size_t start, std::size_t sz) -> PrecompressedBlob {
            if (start >= snap->articles.size() && start != 0) return {};
            const std::size_t take = start < snap->articles.size()
                ? std::min(sz, snap->articles.size() - start) : 0;
            std::vector<const contracts::PublishedArticleRecord*> ptrs;
            ptrs.reserve(take);
            for (std::size_t i = 0; i < take; ++i) ptrs.push_back(&snap->articles[start + i]);
            std::string next_cur;
            if (start + take < snap->articles.size()) {
                std::string full_scope = std::format("{}|latest||0|0", scope_tag);
                next_cur = make_preencoded_list_cursor(
                    cursor_key_, snap->generation, full_scope, static_cast<std::int32_t>(start + take));
            }
            return make_precompressed(contracts::encode_article_list_frame_ptrs(
                snap->generation, static_cast<std::int32_t>(snap->articles.size()), ptrs, next_cur));
        };
        auto preencode_list_page = [&](std::string_view scope_tag, std::size_t sz) -> PrecompressedBlob {
            return preencode_list_slice(scope_tag, 0, sz);
        };
        if (same_top_10 && !prev_snap->preencoded_home_10.raw.empty()) [[likely]] {
            snap->preencoded_home_10 = prev_snap->preencoded_home_10;
        } else {
            snap->preencoded_home_10 = preencode_list_page("home", 10);
        }
        if (same_top_20 && !prev_snap->preencoded_home_20.raw.empty()) [[likely]] {
            snap->preencoded_home_20 = prev_snap->preencoded_home_20;
        } else {
            snap->preencoded_home_20 = preencode_list_page("home", 20);
        }
        if (same_top_10 && !prev_snap->preencoded_archive_10.raw.empty()) [[likely]] {
            snap->preencoded_archive_10 = prev_snap->preencoded_archive_10;
        } else {
            snap->preencoded_archive_10 = preencode_list_page("archive", 10);
        }
        if (same_top_20 && !prev_snap->preencoded_archive_20.raw.empty()) [[likely]] {
            snap->preencoded_archive_20 = prev_snap->preencoded_archive_20;
        } else {
            snap->preencoded_archive_20 = preencode_list_page("archive", 20);
        }
        const std::size_t list_10_pages = snap->articles.empty()
            ? 1 : (snap->articles.size() + 9) / 10;
        snap->preencoded_home_10_pages.resize(list_10_pages);
        snap->preencoded_archive_10_pages.resize(list_10_pages);
        for (std::size_t page = 0; page < list_10_pages; ++page) {
            const std::size_t start = page * 10;
            const std::size_t take = start < snap->articles.size()
                ? std::min<std::size_t>(10, snap->articles.size() - start) : 0;
            if (page == 0) {
                snap->preencoded_home_10_pages[page] = snap->preencoded_home_10;
                snap->preencoded_archive_10_pages[page] = snap->preencoded_archive_10;
                continue;
            }
            const bool reuse_home = prev_snap && page < prev_snap->preencoded_home_10_pages.size() &&
                !prev_snap->preencoded_home_10_pages[page].raw.empty() && list_range_same(start, take);
            const bool reuse_archive = prev_snap && page < prev_snap->preencoded_archive_10_pages.size() &&
                !prev_snap->preencoded_archive_10_pages[page].raw.empty() && list_range_same(start, take);
            snap->preencoded_home_10_pages[page] = reuse_home
                ? prev_snap->preencoded_home_10_pages[page]
                : preencode_list_slice("home", start, 10);
            snap->preencoded_archive_10_pages[page] = reuse_archive
                ? prev_snap->preencoded_archive_10_pages[page]
                : preencode_list_slice("archive", start, 10);
        }
        const std::size_t list_20_pages = snap->articles.empty()
            ? 1 : (snap->articles.size() + 19) / 20;
        snap->preencoded_home_20_pages.resize(list_20_pages);
        for (std::size_t page = 0; page < list_20_pages; ++page) {
            const std::size_t start = page * 20;
            const std::size_t take = start < snap->articles.size()
                ? std::min<std::size_t>(20, snap->articles.size() - start) : 0;
            if (page == 0) {
                snap->preencoded_home_20_pages[page] = snap->preencoded_home_20;
                continue;
            }
            const bool reuse_home = prev_snap && page < prev_snap->preencoded_home_20_pages.size() &&
                !prev_snap->preencoded_home_20_pages[page].raw.empty() && list_range_same(start, take);
            snap->preencoded_home_20_pages[page] = reuse_home
                ? prev_snap->preencoded_home_20_pages[page]
                : preencode_list_slice("home", start, 20);
        }
        snap->preencoded_archive_20_pages.resize(list_20_pages);
        for (std::size_t page = 0; page < list_20_pages; ++page) {
            const std::size_t start = page * 20;
            const std::size_t take = start < snap->articles.size()
                ? std::min<std::size_t>(20, snap->articles.size() - start) : 0;
            if (page == 0) {
                snap->preencoded_archive_20_pages[page] = snap->preencoded_archive_20;
                continue;
            }
            const bool reuse_archive = prev_snap && page < prev_snap->preencoded_archive_20_pages.size() &&
                !prev_snap->preencoded_archive_20_pages[page].raw.empty() && list_range_same(start, take);
            snap->preencoded_archive_20_pages[page] = reuse_archive
                ? prev_snap->preencoded_archive_20_pages[page]
                : preencode_list_slice("archive", start, 20);
        }

        // Neighbor frames encode only their ordered adjacent article entries, not
        // generation. Share the whole byte projection only on an exact input match.
        const bool same_neighbor_inputs = prev_snap && prev_snap->preencoded_neighbor_aeds &&
            prev_snap->preencoded_neighbor_aeds->size() == snap->articles.size() &&
            prev_snap->articles.size() == snap->articles.size() &&
            std::ranges::equal(snap->articles, prev_snap->articles, [](const auto& a, const auto& b) {
                return a.id == b.id && a.created_at_ms == b.created_at_ms && a.title() == b.title();
            });
        if (same_neighbor_inputs) [[likely]] {
            snap->preencoded_neighbor_aeds = prev_snap->preencoded_neighbor_aeds;
        } else {
            // Keep the original dense byte vectors for changed projections; no
            // per-frame reference counts or owners are needed on this path.
            auto frames = std::make_shared<std::vector<std::vector<std::uint8_t>>>();
            frames->resize(snap->articles.size());
            for (std::size_t i = 0; i < snap->articles.size(); ++i) {
                constexpr std::string_view chronological_reason = "chronological";
                const auto chronological = [&](const contracts::PublishedArticleRecord& article) {
                    return contracts::RelatedReadingEntry{
                        article.id, article.created_at_ms, article.title(), std::nullopt, chronological_reason};
                };
                std::optional<contracts::RelatedReadingEntry> previous;
                std::optional<contracts::RelatedReadingEntry> next;
                if (i + 1 < snap->articles.size()) previous = chronological(snap->articles[i + 1]);
                if (i > 0) next = chronological(snap->articles[i - 1]);
                (*frames)[i] = contracts::encode_related_reading_frame(
                    snap->generation, previous, next, {});
            }
            snap->preencoded_neighbor_aeds = std::move(frames);
        }

        const bool same_categories_frame = prev_snap && !prev_snap->preencoded_categories_aeds.empty() &&
            prev_snap->categories.size() == snap->categories.size() &&
            std::ranges::equal(snap->categories, prev_snap->categories, [](const auto& a, const auto& b) {
                return a.id == b.id && a.article_count == b.article_count && a.name == b.name;
            });
        if (same_categories_frame) [[likely]] {
            snap->preencoded_categories_aeds = prev_snap->preencoded_categories_aeds;
            snap->preencoded_categories_gzip = prev_snap->preencoded_categories_gzip;
        } else {
            snap->preencoded_categories_aeds = contracts::encode_category_list_frame(snap->generation, snap->categories);
            snap->preencoded_categories_gzip = maybe_precompress_gzip(snap->preencoded_categories_aeds);
        }
        const bool same_tags_frame = prev_snap && !prev_snap->preencoded_tags_aeds.empty() &&
            prev_snap->tags.size() == snap->tags.size() &&
            prev_snap->tag_counts == snap->tag_counts &&
            std::ranges::equal(snap->tags, prev_snap->tags, [](const auto& a, const auto& b) {
                return a.id == b.id && a.name == b.name;
            });
        if (same_tags_frame) [[likely]] {
            snap->preencoded_tags_aeds = prev_snap->preencoded_tags_aeds;
            snap->preencoded_tags_gzip = prev_snap->preencoded_tags_gzip;
        } else {
            snap->preencoded_tags_aeds = contracts::encode_tag_list_frame(snap->generation, snap->tags, snap->tag_counts);
            snap->preencoded_tags_gzip = maybe_precompress_gzip(snap->preencoded_tags_aeds);
        }
        const bool same_category_metadata = prev_snap &&
            prev_snap->preencoded_category_metadata.size() == snap->categories.size() &&
            std::ranges::equal(snap->categories, prev_snap->categories, [](const auto& a, const auto& b) {
                return a.id == b.id && a.name == b.name && a.description == b.description;
            });
        if (same_category_metadata) [[likely]] {
            snap->preencoded_category_metadata = prev_snap->preencoded_category_metadata;
        } else {
            snap->preencoded_category_metadata.resize(snap->categories.size());
            for (std::size_t i = 0; i < snap->categories.size(); ++i) {
                const auto& c = snap->categories[i];
                snap->preencoded_category_metadata[i] = make_precompressed(
                    contracts::encode_taxonomy_exact_metadata_frame(
                        snap->generation, c.id, false, c.name, c.description, c.article_count));
            }
        }
        const bool same_tag_metadata = prev_snap &&
            prev_snap->preencoded_tag_metadata.size() == snap->tags.size() &&
            prev_snap->tag_counts == snap->tag_counts &&
            std::ranges::equal(snap->tags, prev_snap->tags, [](const auto& a, const auto& b) {
                return a.id == b.id && a.name == b.name && a.description == b.description;
            });
        if (same_tag_metadata) [[likely]] {
            snap->preencoded_tag_metadata = prev_snap->preencoded_tag_metadata;
        } else {
            snap->preencoded_tag_metadata.resize(snap->tags.size());
            for (std::size_t i = 0; i < snap->tags.size(); ++i) {
                const auto& t = snap->tags[i];
                const std::int32_t count = i < snap->tag_counts.size() ? snap->tag_counts[i] : 0;
                snap->preencoded_tag_metadata[i] = make_precompressed(
                    contracts::encode_taxonomy_exact_metadata_frame(
                        snap->generation, t.id, true, t.name, t.description, count));
            }
        }
        auto taxonomy_slot_same = [&](std::uint32_t slot) -> bool {
            if (!prev_snap || slot >= snap->articles.size() || slot >= prev_snap->articles.size()) return false;
            const auto& a = snap->articles[slot];
            const auto& p = prev_snap->articles[slot];
            if (a.id != p.id || a.views != p.views || a.created_at_ms != p.created_at_ms ||
                a.category_id != p.category_id || a.scheduled_at_ms != p.scheduled_at_ms ||
                a.published_at_ms != p.published_at_ms || a.revision != p.revision ||
                a.revision_no != p.revision_no || a.published_generation != p.published_generation ||
                a.publication_no != p.publication_no) {
                return false;
            }
            if (a.category_id > 0 && a.category_name != p.category_name) return false;
            if (a.tags.size() != p.tags.size()) return false;
            for (std::size_t t = 0; t < a.tags.size(); ++t) {
                if (a.tags[t].id != p.tags[t].id || a.tags[t].name != p.tags[t].name) return false;
            }
            return reused_prev_slot[slot] == slot || (a.title() == p.title() && a.summary() == p.summary());
        };
        auto preencode_taxonomy_pages = [&](std::string_view scope_tag, std::int32_t taxonomy_id,
                                            std::span<const std::uint32_t> postings) {
            const std::size_t total = postings.size();
            const std::size_t pages = total == 0 ? 1 : (total + 9) / 10;
            std::vector<PrecompressedBlob> out(pages);
            for (std::size_t page = 0; page < pages; ++page) {
                const std::size_t start = page * 10;
                const std::size_t take = start < total ? std::min<std::size_t>(10, total - start) : 0;
                std::vector<const contracts::PublishedArticleRecord*> ptrs;
                ptrs.reserve(take);
                for (std::size_t i = 0; i < take; ++i) ptrs.push_back(&snap->articles[postings[start + i]]);
                std::string next_cur;
                if (start + take < total) {
                    const auto full_scope = scope_tag == "category"
                        ? std::format("category|latest||{}|0", taxonomy_id)
                        : std::format("tag|latest||0|{}", taxonomy_id);
                    next_cur = make_preencoded_list_cursor(
                        cursor_key_, snap->generation, full_scope, static_cast<std::int32_t>(start + take));
                }
                out[page] = make_precompressed(contracts::encode_article_list_frame_ptrs(
                    snap->generation, static_cast<std::int32_t>(total), ptrs, next_cur));
            }
            return out;
        };
        auto taxonomy_pages_same = [&](std::span<const std::uint32_t> postings,
                                       std::span<const std::uint32_t> prev_postings) -> bool {
            if (!prev_snap || postings.size() != prev_postings.size()) return false;
            if (!std::ranges::equal(postings, prev_postings)) return false;
            for (std::size_t start = 0; start < postings.size(); start += 10) {
                const std::size_t take = std::min<std::size_t>(10, postings.size() - start);
                if (start + take < postings.size() && prev_snap->generation != snap->generation) return false;
                for (std::size_t i = 0; i < take; ++i) {
                    if (!taxonomy_slot_same(postings[start + i])) return false;
                }
            }
            return true;
        };
        snap->preencoded_category_10_pages.resize(snap->categories.size());
        for (std::size_t i = 0; i < snap->categories.size(); ++i) {
            const auto id = snap->categories[i].id;
            std::span<const std::uint32_t> postings;
            if (auto it = snap->articles_by_category.find(id); it != snap->articles_by_category.end()) {
                postings = it->second;
            }
            std::span<const std::uint32_t> prev_postings;
            const bool have_prev = prev_snap && i < prev_snap->categories.size() &&
                prev_snap->categories[i].id == id &&
                i < prev_snap->preencoded_category_10_pages.size() &&
                !prev_snap->preencoded_category_10_pages[i].empty();
            if (have_prev) {
                if (auto it = prev_snap->articles_by_category.find(id); it != prev_snap->articles_by_category.end()) {
                    prev_postings = it->second;
                }
            }
            snap->preencoded_category_10_pages[i] = have_prev && taxonomy_pages_same(postings, prev_postings)
                ? prev_snap->preencoded_category_10_pages[i]
                : preencode_taxonomy_pages("category", id, postings);
        }
        snap->preencoded_tag_10_pages.resize(snap->tags.size());
        for (std::size_t i = 0; i < snap->tags.size(); ++i) {
            const auto id = snap->tags[i].id;
            std::span<const std::uint32_t> postings;
            if (auto it = snap->articles_by_tag.find(id); it != snap->articles_by_tag.end()) {
                postings = it->second;
            }
            std::span<const std::uint32_t> prev_postings;
            const bool have_prev = prev_snap && i < prev_snap->tags.size() &&
                prev_snap->tags[i].id == id &&
                i < prev_snap->preencoded_tag_10_pages.size() &&
                !prev_snap->preencoded_tag_10_pages[i].empty();
            if (have_prev) {
                if (auto it = prev_snap->articles_by_tag.find(id); it != prev_snap->articles_by_tag.end()) {
                    prev_postings = it->second;
                }
            }
            snap->preencoded_tag_10_pages[i] = have_prev && taxonomy_pages_same(postings, prev_postings)
                ? prev_snap->preencoded_tag_10_pages[i]
                : preencode_taxonomy_pages("tag", id, postings);
        }
        if (same_seo && !prev_snap->preencoded_seo_aeds.empty()) {
            snap->preencoded_seo_aeds = prev_snap->preencoded_seo_aeds;
        } else {
            snap->preencoded_seo_aeds = contracts::encode_seo_config_frame(snap->seo);
        }
        if (same_compliance && !prev_snap->preencoded_compliance_aeds.empty()) {
            snap->preencoded_compliance_aeds = prev_snap->preencoded_compliance_aeds;
        } else {
            snap->preencoded_compliance_aeds = contracts::encode_compliance_config_frame(snap->compliance);
        }

        const std::size_t hot_n = std::min<std::size_t>(wire::limits::PublicArticleHotMaxSize, snap->popular_article_order.size());
        std::vector<const contracts::PublishedArticleRecord*> hot_ptrs;
        hot_ptrs.reserve(hot_n);
        for (std::size_t i = 0; i < hot_n; ++i) hot_ptrs.push_back(&snap->articles[snap->popular_article_order[i]]);
        const bool hot_bound_to_prev = prev_hot && prev_snap &&
            prev_hot->bound_snapshot.lock().get() == prev_snap.get() &&
            prev_hot->frames_by_size.size() == wire::limits::PublicArticleHotMaxSize + 1 &&
            prev_hot->etags_by_size.size() == wire::limits::PublicArticleHotMaxSize + 1;
        std::size_t same_hot_prefix = 0;
        if (hot_bound_to_prev) {
            const std::size_t cmp_n = std::min(hot_n, prev_hot->ranked_views.size());
            while (same_hot_prefix < cmp_n) {
                const auto* cur = hot_ptrs[same_hot_prefix];
                if (prev_hot->ranked_views[same_hot_prefix].first != cur->id ||
                    prev_hot->ranked_views[same_hot_prefix].second != cur->views) {
                    break;
                }
                const std::size_t cur_slot = snap->popular_article_order[same_hot_prefix];
                if (reused_prev_slot[cur_slot] == std::numeric_limits<std::uint32_t>::max()) {
                    const auto pit = prev_snap->article_index_by_id.find(cur->id);
                    if (pit == prev_snap->article_index_by_id.end() ||
                        prev_snap->articles[pit->second].title() != cur->title()) {
                        break;
                    }
                }
                ++same_hot_prefix;
            }
        }
        hot_proj = build_hot_projection_from_ptrs(
            snap, hot_ptrs, hot_bound_to_prev ? prev_hot.get() : nullptr, same_hot_prefix,
            caps_.snapshot_prewarm_workers);
    };

    auto run_stage_feeds_sitemap_shells = [&]() {
        const std::size_t feed_limit = std::min<std::size_t>(50, snap->articles.size());
        const std::int64_t latest_ms = snap->articles.empty() ? unix_ms_now() : snap->articles[0].published_at_ms;
        const std::string esc_base = xml_escape(base);

        bool feeds_same = prev_snap &&
            !prev_snap->preencoded_rss.raw.empty() &&
            prev_snap->base_url == base &&
            prev_snap->seo.title == snap->seo.title &&
            prev_snap->seo.description == snap->seo.description &&
            !snap->articles.empty() &&
            std::min<std::size_t>(50, prev_snap->articles.size()) == feed_limit;
        if (feeds_same) {
            for (std::size_t i = 0; i < feed_limit; ++i) {
                const auto& a = snap->articles[i];
                const auto& p = prev_snap->articles[i];
                if (a.id != p.id || a.published_at_ms != p.published_at_ms || a.updated_at_ms != p.updated_at_ms) {
                    feeds_same = false;
                    break;
                }
                if (reused_prev_slot[i] != i && (a.title() != p.title() || a.summary() != p.summary())) {
                    feeds_same = false;
                    break;
                }
            }
        }

        if (feeds_same) {
            snap->preencoded_rss = prev_snap->preencoded_rss;
            snap->preencoded_atom = prev_snap->preencoded_atom;
            snap->preencoded_feed_json_blob = prev_snap->preencoded_feed_json_blob;
        } else {
            {
                std::string rss;
                rss.reserve(512 + feed_limit * 384);
                rss.append("<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
                           "<rss version=\"2.0\"><channel><title>");
                append_xml_escaped(rss, snap->seo.title);
                rss.append("</title><link>");
                rss.append(esc_base);
                rss.append("/</link><description>");
                append_xml_escaped(rss, snap->seo.description);
                rss.append("</description><language>zh-CN</language><lastBuildDate>");
                rss.append(format_rfc2822(latest_ms));
                rss.append("</lastBuildDate>");
                for (std::size_t i = 0; i < feed_limit; ++i) {
                    const auto& a = snap->articles[i];
                    rss.append("<item><title>");
                    append_xml_escaped(rss, a.title());
                    rss.append("</title><link>");
                    rss.append(esc_base);
                    rss.append("/article/");
                    append_dec(rss, a.id);
                    rss.append("</link><guid isPermaLink=\"true\">");
                    rss.append(esc_base);
                    rss.append("/article/");
                    append_dec(rss, a.id);
                    rss.append("</guid><pubDate>");
                    rss.append(format_rfc2822(a.published_at_ms));
                    rss.append("</pubDate><description>");
                    append_xml_escaped(rss, a.summary().empty() ? a.title() : a.summary());
                    rss.append("</description></item>");
                }
                rss.append("</channel></rss>\n");
                snap->preencoded_rss = make_precompressed_view(rss);
            }

            {
                static constexpr std::string_view kAtomNs = "http://www.w3.org/2005/Atom";
                std::string atom;
                atom.reserve(512 + feed_limit * 448);
                atom.append("<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<feed xmlns=\"");
                atom.append(kAtomNs);
                atom.append("\"><title>");
                append_xml_escaped(atom, snap->seo.title);
                atom.append("</title><id>");
                atom.append(esc_base);
                atom.append("/</id><link href=\"");
                atom.append(esc_base);
                atom.append("/\" rel=\"alternate\"/><link href=\"");
                atom.append(esc_base);
                atom.append("/feed/atom.xml\" rel=\"self\"/><updated>");
                atom.append(format_rfc3339(latest_ms));
                atom.append("</updated>");
                for (std::size_t i = 0; i < feed_limit; ++i) {
                    const auto& a = snap->articles[i];
                    atom.append("<entry><title>");
                    append_xml_escaped(atom, a.title());
                    atom.append("</title><id>");
                    atom.append(esc_base);
                    atom.append("/article/");
                    append_dec(atom, a.id);
                    atom.append("</id><link href=\"");
                    atom.append(esc_base);
                    atom.append("/article/");
                    append_dec(atom, a.id);
                    atom.append("\" rel=\"alternate\"/><published>");
                    atom.append(format_rfc3339(a.published_at_ms));
                    atom.append("</published><updated>");
                    atom.append(format_rfc3339(a.updated_at_ms));
                    atom.append("</updated><summary type=\"text\">");
                    append_xml_escaped(atom, a.summary().empty() ? a.title() : a.summary());
                    atom.append("</summary></entry>");
                }
                atom.append("</feed>\n");
                snap->preencoded_atom = make_precompressed_view(atom);
            }

            {
                std::string jf;
                jf.reserve(256 + feed_limit * 384);
                jf.append("{\"version\":\"https://jsonfeed.org/version/1.1\",\"title\":");
                json::append_quoted_string(jf, snap->seo.title);
                jf.append(",\"home_page_url\":");
                std::string tmp_url;
                tmp_url.reserve(base.size() + 32);
                tmp_url.assign(base);
                tmp_url.push_back('/');
                json::append_quoted_string(jf, tmp_url);
                jf.append(",\"feed_url\":");
                tmp_url.assign(base);
                tmp_url.append("/feed/feed.json");
                json::append_quoted_string(jf, tmp_url);
                jf.append(",\"description\":");
                json::append_quoted_string(jf, snap->seo.description);
                jf.append(",\"items\":[");
                for (std::size_t i = 0; i < feed_limit; ++i) {
                    if (i > 0) jf.push_back(',');
                    const auto& a = snap->articles[i];
                    const std::string_view sum_or_title = a.summary().empty() ? a.title() : a.summary();
                    jf.append("{\"id\":\"");
                    append_dec(jf, a.id);
                    jf.append("\",\"url\":");
                    tmp_url.assign(base);
                    tmp_url.append("/article/");
                    append_dec(tmp_url, a.id);
                    json::append_quoted_string(jf, tmp_url);
                    jf.append(",\"title\":");
                    json::append_quoted_string(jf, a.title());
                    jf.append(",\"summary\":");
                    json::append_quoted_string(jf, sum_or_title);
                    jf.append(",\"content_text\":");
                    json::append_quoted_string(jf, sum_or_title);
                    jf.append(",\"date_published\":\"");
                    jf.append(format_rfc3339(a.published_at_ms));
                    jf.append("\",\"date_modified\":\"");
                    jf.append(format_rfc3339(a.updated_at_ms));
                    jf.append("\"}");
                }
                jf.append("]}");
                snap->preencoded_feed_json_blob = make_precompressed_view(jf);
            }
        }

        {
            constexpr std::size_t kPageSize = 45'000;
            static_assert(2 + kKnownSlugs.size() <= kPageSize);
            constexpr std::string_view ns = "http://www.sitemaps.org/schemas/sitemap/0.9";
            const auto& static_pages = snap->site_pages->aeds_by_slug;
            const bool all_static_pages = static_pages.size() == kKnownSlugs.size();
            const std::size_t articles_begin = 2 + static_pages.size();
            const std::size_t categories_begin = articles_begin + snap->articles.size();
            const std::size_t tags_begin = categories_begin + snap->categories.size();
            const std::size_t url_count = tags_begin + snap->tags.size();
            const std::size_t page_count = 1 + (url_count - 1) / kPageSize;
            const auto on_page = [](const auto& values, std::size_t group_begin, std::size_t index) {
                const auto group = std::span(values);
                const auto begin = std::max(index * kPageSize, group_begin);
                const auto end = std::min((index + 1) * kPageSize, group_begin + group.size());
                return begin < end ? group.subspan(begin - group_begin, end - begin) : group.first(0);
            };

            const auto same_static_pages = [&] {
                if (snap->site_pages.get() == prev_site_pages) return true;
                if (!prev_site_pages) return static_pages.empty();
                const auto& previous = prev_site_pages->aeds_by_slug;
                return static_pages.size() == previous.size() &&
                    (all_static_pages || std::ranges::all_of(static_pages, [&](const auto& entry) {
                        return previous.contains(entry.first);
                    }));
            };
            const bool same_layout = prev_snap && prev_snap->sitemap &&
                prev_snap->base_url == base && !snap->articles.empty() &&
                prev_snap->articles.size() == snap->articles.size() &&
                prev_snap->categories.size() == snap->categories.size() &&
                prev_snap->tags.size() == snap->tags.size() && same_static_pages();
            const bool same_latest_day = same_layout && same_sitemap_day(prev_snap->articles.front().published_at_ms, latest_ms);
            const auto same_page = [&](std::size_t index) {
                const auto categories = on_page(snap->categories, categories_begin, index);
                const auto tags = on_page(snap->tags, tags_begin, index);
                if (!same_latest_day && (index == 0 || !categories.empty() || !tags.empty())) return false;

                const auto same_article = [](const auto& a, const auto& previous) {
                    return a.id == previous.id && same_sitemap_day(std::max(a.updated_at_ms, a.published_at_ms),
                        std::max(previous.updated_at_ms, previous.published_at_ms));
                };
                const auto id = [](const auto& value) { return value.id; };
                return std::ranges::equal(on_page(snap->articles, articles_begin, index),
                           on_page(prev_snap->articles, articles_begin, index), same_article) &&
                       std::ranges::equal(categories, on_page(prev_snap->categories, categories_begin, index), {}, id, id) &&
                       std::ranges::equal(tags, on_page(prev_snap->tags, tags_begin, index), {}, id, id);
            };

            std::size_t first_changed = 0;
            if (same_layout) {
                while (first_changed < page_count && same_page(first_changed)) ++first_changed;
            }
            if (first_changed == page_count) {
                snap->sitemap = prev_snap->sitemap;
            } else {
                const std::string header = std::format("<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<urlset xmlns=\"{}\">", ns);
                std::string page;
                page.reserve(128 + std::min(kPageSize, url_count) * 96);
                SitemapDates dates;
                const auto append_url = [&](std::string_view prefix, std::string_view suffix, std::int64_t mod_ms) {
                    page += "<url><loc>";
                    page += esc_base;
                    page += prefix;
                    page += suffix;
                    page += "</loc>";
                    if (mod_ms > 0) {
                        page += "<lastmod>";
                        dates.append(page, mod_ms);
                        page += "</lastmod>";
                    }
                    page += "</url>";
                };
                const auto append_id = [&](std::string_view prefix, std::int32_t id, std::int64_t mod_ms) {
                    char digits[12];
                    const auto end = std::to_chars(std::begin(digits), std::end(digits), id).ptr;
                    append_url(prefix, std::string_view(digits, end), mod_ms);
                };
                const auto render_page = [&](std::size_t index) {
                    page = header;
                    if (index == 0) {
                        append_url("/", {}, latest_ms);
                        append_url("/archive", {}, latest_ms);
                        for (auto slug : kKnownSlugs) {
                            if (all_static_pages || static_pages.contains(std::string(slug))) append_url("/", slug, 0);
                        }
                    }
                    for (const auto& a : on_page(snap->articles, articles_begin, index)) {
                        append_id("/article/", a.id, std::max(a.updated_at_ms, a.published_at_ms));
                    }
                    for (const auto& c : on_page(snap->categories, categories_begin, index)) append_id("/category/", c.id, latest_ms);
                    for (const auto& t : on_page(snap->tags, tags_begin, index)) append_id("/tag/", t.id, latest_ms);
                    page += "</urlset>\n";
                    return make_precompressed_view(page);
                };

                auto sitemap = std::make_shared<SitemapProjection>();
                if (page_count == 1) {
                    sitemap->root = render_page(0);
                } else {
                    sitemap->pages.reserve(page_count);
                    for (std::size_t i = 0; i < page_count; ++i) {
                        if (i < first_changed || (same_layout && i != first_changed && same_page(i))) {
                            sitemap->pages.push_back(prev_snap->sitemap->pages[i]);
                        } else {
                            sitemap->pages.push_back(std::make_shared<const PrecompressedBlob>(render_page(i)));
                        }
                    }
                    if (same_layout) {
                        sitemap->root = prev_snap->sitemap->root;
                    } else {
                        std::string index = std::format("<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<sitemapindex xmlns=\"{}\">", ns);
                        for (std::size_t i = 0; i < page_count; ++i) {
                            std::format_to(std::back_inserter(index), "<sitemap><loc>{}/sitemap/{}.xml</loc></sitemap>", esc_base, i + 1);
                        }
                        index += "</sitemapindex>\n";
                        sitemap->root = make_precompressed_view(index);
                    }
                }
                snap->sitemap = std::move(sitemap);
            }
        }

        if (prev_snap && prev_snap->base_url == base && !prev_snap->preencoded_robots_txt.empty()) {
            snap->preencoded_robots_txt = prev_snap->preencoded_robots_txt;
        } else {
            snap->preencoded_robots_txt = to_bytes(std::format(
                "User-agent: *\nAllow: /\nAllow: /feed/\nAllow: /sitemap.xml\nAllow: /robots.txt\n"
                "Disallow: /login\nDisallow: /register\nDisallow: /recover\nDisallow: /user\nDisallow: /admin\nDisallow: /api/\n"
                "Disallow: /search/index.bin\nDisallow: /search/patches/\nSitemap: {}/sitemap.xml\n", base));
        }

        if (same_seo && !prev_snap->preencoded_manifest_json.empty()) {
            snap->preencoded_manifest_json = prev_snap->preencoded_manifest_json;
        } else {
            json::Object mf;
            mf.emplace_back("name", snap->seo.manifest_name);
            mf.emplace_back("short_name", snap->seo.manifest_short_name);
            mf.emplace_back("start_url", "/");
            mf.emplace_back("display", "standalone");
            if (!snap->seo.theme_color.empty()) mf.emplace_back("theme_color", snap->seo.theme_color);
            if (!snap->seo.background_color.empty()) mf.emplace_back("background_color", snap->seo.background_color);
            json::Array icons;
            auto push_icon = [&](std::string_view src, std::string_view sizes, std::string_view purpose) {
                if (src.empty()) return;
                icons.emplace_back(json::obj(
                    "src", std::string(src),
                    "sizes", std::string(sizes),
                    "type", std::string("image/png"),
                    "purpose", std::string(purpose)));
            };
            if (!snap->seo.pwa_icon_192_url.empty() || !snap->seo.pwa_icon_512_url.empty() || !snap->seo.pwa_maskable_icon_url.empty()) {
                push_icon(snap->seo.pwa_icon_192_url, "192x192", "any");
                push_icon(snap->seo.pwa_icon_512_url, "512x512", "any");
                push_icon(snap->seo.pwa_maskable_icon_url, "512x512", "maskable");
            } else {
                push_icon("/assets/favicon/android-chrome-192x192.png", "192x192", "any");
                push_icon("/assets/favicon/android-chrome-512x512.png", "512x512", "any");
                push_icon("/assets/favicon/maskable-icon-192x192.png", "192x192", "maskable");
                push_icon("/assets/favicon/maskable-icon-512x512.png", "512x512", "maskable");
            }
            mf.emplace_back("icons", std::move(icons));
            snap->preencoded_manifest_json = to_bytes(json::stringify(json::Value(std::move(mf))));
        }

        snap->index_shell_chrome_meta = same_seo && same_compliance ? prev_snap->index_shell_chrome_meta
            : public_chrome_meta(snap->seo, snap->compliance, true);
        if (can_reuse_same_base && !prev_snap->preencoded_index_shell_html.empty()) [[likely]] {
            snap->preencoded_index_shell_html = prev_snap->preencoded_index_shell_html;
            snap->preencoded_index_shell_gzip = prev_snap->preencoded_index_shell_gzip;
            snap->preencoded_index_shell_en_html = prev_snap->preencoded_index_shell_en_html;
            snap->preencoded_index_shell_en_gzip = prev_snap->preencoded_index_shell_en_gzip;
        } else {
            auto zh_shell = make_precompressed(to_bytes(render_v2_shell_html(
                snap->web_template_html, snap->appearance_active, snap->seo, base, {}, {}, {},
                "zh-CN", false, false, "/")));
            snap->preencoded_index_shell_html = std::move(zh_shell.raw);
            snap->preencoded_index_shell_gzip = std::move(zh_shell.gzip);

            auto en_shell = make_precompressed(to_bytes(render_v2_shell_html(
                snap->web_template_html, snap->appearance_active, snap->seo, base, {}, {}, {},
                "en", false, false, "/")));
            snap->preencoded_index_shell_en_html = std::move(en_shell.raw);
            snap->preencoded_index_shell_en_gzip = std::move(en_shell.gzip);
        }

        if (!snap->index_shell_chrome_meta.empty()) {
            if (can_reuse_same_base && prev_snap->index_shell_chrome_meta == snap->index_shell_chrome_meta) {
                snap->preencoded_public_index = prev_snap->preencoded_public_index;
                snap->preencoded_public_index_en = prev_snap->preencoded_public_index_en;
            } else {
                auto render_index = [&](std::string_view locale) {
                    return make_precompressed(to_bytes(render_v2_shell_html(
                        snap->web_template_html, snap->appearance_active, snap->seo, base, {}, {}, {},
                        locale, false, false, "/", {}, snap->index_shell_chrome_meta)));
                };
                snap->preencoded_public_index = render_index("zh-CN");
                snap->preencoded_public_index_en = render_index("en");
            }
        }

        if (can_reuse_same_base && !prev_snap->preencoded_admin_shell_html.empty()) [[likely]] {
            snap->preencoded_admin_shell_html = prev_snap->preencoded_admin_shell_html;
            snap->preencoded_admin_shell_gzip = prev_snap->preencoded_admin_shell_gzip;
        } else {
            auto adm_shell = make_precompressed(to_bytes(render_v2_shell_html(
                snap->web_template_html, false, snap->seo, base, {}, {}, {},
                {}, true, true, {})));
            snap->preencoded_admin_shell_html = std::move(adm_shell.raw);
            snap->preencoded_admin_shell_gzip = std::move(adm_shell.gzip);
        }
    };

    auto run_stage_search = [&]() {
        // LSM Incremental Search Build (reuses unchanged docs/segments/FSPK shards + generates FSPT delta + 32 MiB disk spool)
        snap->search_engine.build_incremental(
            snap->generation,
            snap->articles,
            prev_snap ? &prev_snap->search_engine : nullptr,
            caps_.local_search_corpus,
            caps_.wide_search_corpus,
            32 * 1024 * 1024,
            caps_.snapshot_search_workers);
    };

    const bool heavy_prewarm = (!can_reuse_same_base && prewarm_n >= 4) || prewarm_misses.size() >= 4;
    if (heavy_prewarm) {
        // Cold or bulk rebuild: keep search + prewarm OUTSIDE outer pool batches so each saturates
        // all P-cores via PersistentCpuBatchPool without nested-worker serialization, and overlap
        // the two single-threaded projection builders (lists/hot + feeds/sitemap/shells) concurrently.
        run_stage_prewarm(caps_.snapshot_prewarm_workers);
        const std::size_t stage_workers = (caps_.snapshot_prewarm_workers == 0)
            ? 2uz
            : std::min<std::size_t>(2uz, caps_.snapshot_prewarm_workers);
        sys::run_heavy_cpu_batch(2, stage_workers, [&](std::size_t stage) {
            if (stage == 0) run_stage_lists_and_hot();
            else run_stage_feeds_sitemap_shells();
        });
        run_stage_search();
    } else if (!can_reuse_same_base || !prewarm_misses.empty() || !prev_snap ||
               prev_snap->generation != snap->generation) {
        // Warm mutation / publish: overlap all 3 non-nested stages across 3 P-cores, then run
        // incremental search with full multi-core pool access.
        const std::size_t stage_workers = (caps_.snapshot_prewarm_workers == 0)
            ? 3uz
            : std::min<std::size_t>(3uz, caps_.snapshot_prewarm_workers);
        sys::run_heavy_cpu_batch(3, stage_workers, [&](std::size_t stage) {
            if (stage == 0) run_stage_prewarm(1);
            else if (stage == 1) run_stage_lists_and_hot();
            else run_stage_feeds_sitemap_shells();
        });
        run_stage_search();
    } else {
        // Zero-change warm rebuild (100% cache reuse across all projections): run inline with zero thread wakeups!
        run_stage_prewarm(1);
        run_stage_lists_and_hot();
        run_stage_feeds_sitemap_shells();
        run_stage_search();
    }

    {
        constexpr std::size_t kPageSize = wire::limits::SearchIndexPageSize;
        const std::size_t total_articles = snap->articles.size();
        const std::size_t total_pages = std::max<std::size_t>(1, (total_articles + kPageSize - 1) / kPageSize);
        const auto fas4_article_equal = [](const contracts::PublishedArticleRecord& a,
                                           const contracts::PublishedArticleRecord& b) {
            if (a.id != b.id || a.views != b.views || a.created_at_ms != b.created_at_ms ||
                a.category_id != b.category_id || a.revision != b.revision || a.revision_no != b.revision_no ||
                a.published_generation != b.published_generation || a.publication_no != b.publication_no ||
                a.title() != b.title() || a.summary() != b.summary() || a.tags.size() != b.tags.size()) {
                return false;
            }
            if (a.category_id > 0 && a.category_name != b.category_name) return false;
            for (std::size_t t = 0; t < a.tags.size(); ++t) {
                if (a.tags[t].id != b.tags[t].id || a.tags[t].name != b.tags[t].name) return false;
            }
            return true;
        };
        if (total_pages > wire::limits::SearchIndexMaxPages) {
            snap->preencoded_search_index_pages.clear();
        } else {
            snap->preencoded_search_index_pages.resize(total_pages);
            for (std::size_t page = 0; page < total_pages; ++page) {
                const std::size_t start = page * kPageSize;
                const std::size_t end = std::min(total_articles, start + kPageSize);
                bool reuse_page = prev_snap && page < prev_snap->preencoded_search_index_pages.size() &&
                    !prev_snap->preencoded_search_index_pages[page].empty() &&
                    prev_snap->articles.size() >= end && snap->articles.size() >= end;
                if (reuse_page) {
                    for (std::size_t i = start; i < end; ++i) {
                        if (!fas4_article_equal(snap->articles[i], prev_snap->articles[i])) {
                            reuse_page = false;
                            break;
                        }
                    }
                    if (reuse_page && start == end && prev_snap->articles.size() != snap->articles.size()) {
                        reuse_page = false;
                    }
                }
                if (reuse_page) {
                    snap->preencoded_search_index_pages[page] = prev_snap->preencoded_search_index_pages[page];
                    continue;
                }
                std::vector<contracts::SearchHit> hits;
                hits.reserve(end - start);
                for (std::size_t i = start; i < end; ++i) {
                    contracts::SearchHit hit;
                    hit.article_id = snap->articles[i].id;
                    hits.push_back(hit);
                }
                snap->preencoded_search_index_pages[page] =
                    snap->search_engine.encode_legacy_fas4_frame(snap->generation, hits, snap->articles);
            }
        }
    }

    lease_.require_current();
    store_snapshot(snap, std::move(hot_proj));
    return snap;
}

void InboxStreamHub::register_reader_socket(Uuid user_uuid, std::shared_ptr<http::WebSocketConnection> ws) {
    if (!ws) return;
    std::lock_guard lk(mu_);
    reader_socket_owner_[ws.get()] = user_uuid;
    reader_sockets_[user_uuid].push_back(std::move(ws));
}

void InboxStreamHub::unregister_reader_socket(Uuid user_uuid, const std::shared_ptr<http::WebSocketConnection>& ws) {
    std::lock_guard lk(mu_);
    if (ws) reader_socket_owner_.erase(ws.get());
    auto it = reader_sockets_.find(user_uuid);
    if (it == reader_sockets_.end()) return;
    std::erase_if(it->second, [&](const std::weak_ptr<http::WebSocketConnection>& w) {
        auto sp = w.lock();
        return !sp || sp == ws;
    });
    if (it->second.empty()) {
        reader_sockets_.erase(it);
        reader_last_wake_ns_.erase(user_uuid);
    }
}

void InboxStreamHub::unregister_reader_socket(const std::shared_ptr<http::WebSocketConnection>& ws) {
    if (!ws) return;
    std::lock_guard lk(mu_);
    auto oit = reader_socket_owner_.find(ws.get());
    if (oit == reader_socket_owner_.end()) return;
    const Uuid user_uuid = oit->second;
    reader_socket_owner_.erase(oit);
    auto it = reader_sockets_.find(user_uuid);
    if (it == reader_sockets_.end()) return;
    std::erase_if(it->second, [&](const std::weak_ptr<http::WebSocketConnection>& w) {
        auto sp = w.lock();
        return !sp || sp == ws;
    });
    if (it->second.empty()) {
        reader_sockets_.erase(it);
        reader_last_wake_ns_.erase(user_uuid);
    }
}

void InboxStreamHub::notify_reader(Uuid user_uuid, std::span<const std::uint8_t> wake_frame) {
    constexpr std::int64_t kCoalesceNs = 250'000'000LL; // V2 250ms burst coalescing
    std::vector<std::shared_ptr<http::WebSocketConnection>> targets;
    {
        std::lock_guard lk(mu_);
        auto it = reader_sockets_.find(user_uuid);
        if (it == reader_sockets_.end()) return;
        std::int64_t now_ns = monotonic_ns();
        auto& last_ns = reader_last_wake_ns_[user_uuid];
        if (last_ns != 0 && (now_ns - last_ns) < kCoalesceNs) return;
        last_ns = now_ns;
        for (auto wit = it->second.begin(); wit != it->second.end();) {
            if (auto sp = wit->lock(); sp && sp->is_open()) {
                targets.push_back(std::move(sp));
                ++wit;
            } else {
                wit = it->second.erase(wit);
            }
        }
    }
    if (targets.empty()) return;
    // Zero-copy shared pre-framed RFC 6455 fanout (1 frame allocation across all subscribers!)
    auto shared = http::WebSocketConnection::encode_binary_frame(wake_frame);
    for (const auto& t : targets) (void)t->send_preframed(shared);
}

void InboxStreamHub::register_admin_socket(std::shared_ptr<http::WebSocketConnection> ws) {
    std::lock_guard lk(mu_);
    admin_sockets_.push_back(std::move(ws));
}

void InboxStreamHub::unregister_admin_socket(const std::shared_ptr<http::WebSocketConnection>& ws) {
    std::lock_guard lk(mu_);
    std::erase_if(admin_sockets_, [&](const std::weak_ptr<http::WebSocketConnection>& w) {
        auto sp = w.lock();
        return !sp || sp == ws;
    });
}

void InboxStreamHub::notify_admins(std::span<const std::uint8_t> wake_frame) {
    constexpr std::int64_t kCoalesceNs = 250'000'000LL;
    std::vector<std::shared_ptr<http::WebSocketConnection>> targets;
    {
        std::lock_guard lk(mu_);
        std::int64_t now_ns = monotonic_ns();
        if (admin_last_wake_ns_ != 0 && (now_ns - admin_last_wake_ns_) < kCoalesceNs) return;
        admin_last_wake_ns_ = now_ns;
        for (auto wit = admin_sockets_.begin(); wit != admin_sockets_.end();) {
            if (auto sp = wit->lock(); sp && sp->is_open()) {
                targets.push_back(std::move(sp));
                ++wit;
            } else {
                wit = admin_sockets_.erase(wit);
            }
        }
    }
    if (targets.empty()) return;
    auto shared = http::WebSocketConnection::encode_binary_frame(wake_frame);
    for (const auto& t : targets) (void)t->send_preframed(shared);
}

// =============================================================================
// SessionProjection (16-Shard Shared-Read CLOCK Table + Negative Cache + Explicit Revocation)
// =============================================================================
SessionProjection::SessionProjection() = default;

std::pair<std::uint32_t, std::size_t> SessionProjection::find_slot(
    const Shard& sh, const std::array<std::uint8_t, 48>& key, std::size_t h) noexcept {
    if (sh.ht.empty()) return {~0u, 0};
    const std::size_t mask = sh.ht.size() - 1;
    std::size_t b = (h >> 4) & mask;
    while (sh.ht[b] != 0u) {
        const std::uint32_t idx = sh.ht[b] - 1u;
        const Slot& s = sh.slots[idx];
        if (s.hash == h && s.key == key) return {idx, b};
        b = (b + 1) & mask;
    }
    return {~0u, b};
}

void SessionProjection::put_entry(
    Shard& sh, const std::array<std::uint8_t, 48>& key, std::size_t h,
    std::optional<AuthenticatedActor> actor, std::int64_t until_ms) {
    auto erase_bucket = [&](std::size_t b) noexcept {
        const std::size_t mask = sh.ht.size() - 1;
        std::size_t cur = b;
        std::size_t nxt = (cur + 1) & mask;
        while (sh.ht[nxt] != 0u) {
            const std::size_t home = (sh.slots[sh.ht[nxt] - 1u].hash >> 4) & mask;
            if (((cur - home) & mask) < ((nxt - home) & mask)) {
                sh.ht[cur] = sh.ht[nxt];
                cur = nxt;
            }
            nxt = (nxt + 1) & mask;
        }
        sh.ht[cur] = 0u;
    };
    if (auto [existing, _] = find_slot(sh, key, h); existing != ~0u) {
        Slot& s = sh.slots[existing];
        s.actor = std::move(actor);
        s.cache_until_ms = until_ms;
        s.referenced.store(1, std::memory_order_relaxed);
        return;
    }
    if (sh.count >= MaxEntriesPerShard && !sh.slots.empty()) {
        // CLOCK eviction: find first unreferenced occupied slot (2nd chance sweeps referenced -> 0).
        const std::size_t n = sh.slots.size();
        for (std::size_t probed = 0; probed < n * 2 + 1; ++probed) {
            const std::size_t idx = sh.clock_hand % n;
            sh.clock_hand = (idx + 1) % n;
            Slot& s = sh.slots[idx];
            if (!s.occupied) continue;
            if (s.referenced.load(std::memory_order_relaxed) != 0) {
                s.referenced.store(0, std::memory_order_relaxed);
                continue;
            }
            const std::size_t mask = sh.ht.size() - 1;
            std::size_t b = (s.hash >> 4) & mask;
            while (sh.ht[b] != idx + 1u) b = (b + 1) & mask;
            erase_bucket(b);
            s.key = key;
            s.actor = std::move(actor);
            s.cache_until_ms = until_ms;
            s.hash = h;
            s.referenced.store(1, std::memory_order_relaxed);
            std::size_t nb = (h >> 4) & mask;
            while (sh.ht[nb] != 0u) nb = (nb + 1) & mask;
            sh.ht[nb] = static_cast<std::uint32_t>(idx + 1u);
            return;
        }
    }
    if (sh.ht.empty() || (sh.count + 1) * 2 >= sh.ht.size()) {
        const std::size_t new_cap = sh.ht.empty() ? 32uz : (sh.ht.size() * 2);
        sh.ht.assign(new_cap, 0u);
        const std::size_t mask = new_cap - 1;
        for (std::size_t i = 0; i < sh.slots.size(); ++i) {
            if (!sh.slots[i].occupied) continue;
            std::size_t b = (sh.slots[i].hash >> 4) & mask;
            while (sh.ht[b] != 0u) b = (b + 1) & mask;
            sh.ht[b] = static_cast<std::uint32_t>(i + 1u);
        }
    }
    std::uint32_t idx = ~0u;
    for (std::size_t i = 0; i < sh.slots.size(); ++i) {
        if (!sh.slots[i].occupied) { idx = static_cast<std::uint32_t>(i); break; }
    }
    if (idx == ~0u) {
        idx = static_cast<std::uint32_t>(sh.slots.size());
        sh.slots.emplace_back();
    }
    Slot& s = sh.slots[idx];
    s.key = key;
    s.actor = std::move(actor);
    s.cache_until_ms = until_ms;
    s.hash = h;
    s.referenced.store(1, std::memory_order_relaxed);
    s.occupied = true;
    const std::size_t mask = sh.ht.size() - 1;
    std::size_t b = (h >> 4) & mask;
    while (sh.ht[b] != 0u) b = (b + 1) & mask;
    sh.ht[b] = idx + 1u;
    ++sh.count;
}

SessionProjection::LookupResult SessionProjection::try_lookup(const std::array<std::uint8_t, 48>& digest) const noexcept {
    const std::size_t h = hash_digest(digest);
    const Shard& sh = shards_[h & (NumShards - 1)];
    std::shared_lock lk(sh.mu, std::try_to_lock);
    if (!lk.owns_lock()) [[unlikely]] return {false, std::nullopt};
    const auto [idx, _] = find_slot(sh, digest, h);
    if (idx == ~0u) return {false, std::nullopt};
    const Slot& s = sh.slots[idx];
    const std::int64_t now_ms = unix_ms_now();
    if (now_ms >= s.cache_until_ms || (s.actor.has_value() && now_ms >= s.actor->expires_at_ms)) {
        return {false, std::nullopt};
    }
    if (s.referenced.load(std::memory_order_relaxed) == 0) {
        const_cast<Slot&>(s).referenced.store(1, std::memory_order_relaxed);
    }
    return {true, s.actor};
}

SessionProjection::LookupResult SessionProjection::lookup(const std::array<std::uint8_t, 48>& digest) const {
    const std::size_t h = hash_digest(digest);
    const Shard& sh = shards_[h & (NumShards - 1)];
    const std::int64_t now_ms = unix_ms_now();
    std::shared_lock lk(sh.mu);
    const auto [idx, _] = find_slot(sh, digest, h);
    if (idx == ~0u) return {false, std::nullopt};
    const Slot& s = sh.slots[idx];
    if (now_ms >= s.cache_until_ms || (s.actor.has_value() && now_ms >= s.actor->expires_at_ms)) {
        return {false, std::nullopt};
    }
    // Avoid dirtying the cache line on repeated hits (only flip 0 -> 1 once per CLOCK sweep).
    if (s.referenced.load(std::memory_order_relaxed) == 0) {
        const_cast<Slot&>(s).referenced.store(1, std::memory_order_relaxed);
    }
    return {true, s.actor};
}

void SessionProjection::store_positive(const std::array<std::uint8_t, 48>& digest, const AuthenticatedActor& actor, std::int64_t ttl_ms) {
    const std::size_t h = hash_digest(digest);
    Shard& sh = shards_[h & (NumShards - 1)];
    const std::int64_t until = std::min(actor.expires_at_ms, unix_ms_now() + ttl_ms);
    std::unique_lock lk(sh.mu);
    put_entry(sh, digest, h, actor, until);
}

void SessionProjection::store_negative(const std::array<std::uint8_t, 48>& digest, std::int64_t ttl_ms) {
    const std::size_t h = hash_digest(digest);
    Shard& sh = shards_[h & (NumShards - 1)];
    const std::int64_t until = unix_ms_now() + ttl_ms;
    std::unique_lock lk(sh.mu);
    put_entry(sh, digest, h, std::nullopt, until);
}

void SessionProjection::invalidate_digest(const std::array<std::uint8_t, 48>& digest) {
    const std::size_t h = hash_digest(digest);
    Shard& sh = shards_[h & (NumShards - 1)];
    std::unique_lock lk(sh.mu);
    const auto [idx, bucket] = find_slot(sh, digest, h);
    if (idx == ~0u) return;
    const std::size_t mask = sh.ht.size() - 1;
    std::size_t cur = bucket;
    std::size_t nxt = (cur + 1) & mask;
    while (sh.ht[nxt] != 0u) {
        const std::size_t home = (sh.slots[sh.ht[nxt] - 1u].hash >> 4) & mask;
        if (((cur - home) & mask) < ((nxt - home) & mask)) {
            sh.ht[cur] = sh.ht[nxt];
            cur = nxt;
        }
        nxt = (nxt + 1) & mask;
    }
    sh.ht[cur] = 0u;
    sh.slots[idx].actor.reset();
    sh.slots[idx].occupied = false;
    --sh.count;
}

void SessionProjection::invalidate_actor(const Uuid& actor_uuid, bool /*is_admin*/) {
    for (auto& sh : shards_) {
        std::unique_lock lk(sh.mu);
        if (sh.count == 0) continue;
        bool removed = false;
        for (auto& s : sh.slots) {
            if (s.occupied && s.actor.has_value() && s.actor->uuid == actor_uuid) {
                s.actor.reset();
                s.occupied = false;
                --sh.count;
                removed = true;
            }
        }
        if (removed && !sh.ht.empty()) {
            std::fill(sh.ht.begin(), sh.ht.end(), 0u);
            const std::size_t mask = sh.ht.size() - 1;
            for (std::size_t i = 0; i < sh.slots.size(); ++i) {
                if (!sh.slots[i].occupied) continue;
                std::size_t b = (sh.slots[i].hash >> 4) & mask;
                while (sh.ht[b] != 0u) b = (b + 1) & mask;
                sh.ht[b] = static_cast<std::uint32_t>(i + 1u);
            }
        }
    }
}

// =============================================================================
// SiteTrafficAggregator, TrafficRegionMatcher, and AdminSessionDigestTracker live in traffic_analytics.cpp.

std::optional<AuthenticatedActor> ServerRuntimeContext::optional_reader_with_digest(
    pg::PgConnection& db,
    const std::array<std::uint8_t, 48>& digest,
    bool check_cache) const {
    if (check_cache && session_cache) {
        auto cached = session_cache->lookup(digest);
        if (cached.hit) return cached.actor;
    }

    std::optional<AuthenticatedActor> found;
    (void)db.query_each_args(
        "SELECT u.id, u.name, u.generation, s.expires_at, COALESCE(ps.account_id, 0), s.totp_verified_at, "
        "       sr.family_id, sr.idle_expires_at, u.role, s.device_pq_id "
        "FROM public.user_session s "
        "JOIN public.blog_user u ON u.id = s.user_id "
        "LEFT JOIN public.passkey_subject ps ON ps.user_id = u.id "
        "LEFT JOIN public.site_session_refresh sr ON sr.access_digest = s.digest AND sr.idle_expires_at > pg_catalog.clock_timestamp() "
        "WHERE s.digest = $1 AND u.enabled AND s.generation = u.generation "
        "  AND s.expires_at > pg_catalog.clock_timestamp()",
        [&](const pg::PgRowView& rv) {
            if (found.has_value() || rv.size() < 10) return;
            AuthenticatedActor actor;
            actor.uuid = rv.as_uuid(0);
            actor.handle_or_name = rv.as_str(1);
            actor.generation = rv.as_i64(2);
            actor.expires_at_ms = rv.as_unix_ms(3);
            actor.account_id = rv.as_i32(4);
            if (!rv.is_null(5)) actor.totp_verified_at_ms = rv.as_unix_ms(5);
            if (!rv.is_null(6)) {
                actor.refresh_family_id = rv.as_uuid(6);
                actor.refresh_idle_expires_at_ms = rv.as_unix_ms(7);
            }
            actor.is_admin = (rv.as_str(8) == "admin");
            if (!rv.is_null(9)) actor.device_pq_id = rv.as_uuid(9);
            actor.token_digest = digest;
            actor.session_id_hex = to_lower_hex(digest);
            if (actor.is_admin) {
                actor.permission_session = admin_permission_binding(digest);
            }
            found.emplace(std::move(actor));
        },
        digest);
    if (!found.has_value()) {
        if (session_cache) session_cache->store_negative(digest, 2000);
        return std::nullopt;
    }
    if (session_cache) session_cache->store_positive(digest, *found, found->is_admin ? 5000 : 15000);
    return found;
}

std::optional<AuthenticatedActor> ServerRuntimeContext::optional_reader(
    pg::PgConnection& db,
    const http::Request& req) const {
    auto tok = req.cookie(capabilities.session_cookie_name());
    auto dig_opt = tok ? reuse_session_token_digest_384(*tok) : std::nullopt;
    if (!dig_opt) return std::nullopt;
    return optional_reader_with_digest(db, *dig_opt, true);
}

ServerRuntimeContext::ParsedAdminPrecheck ServerRuntimeContext::precheck_admin_request(const http::Request& req) const {
    if (!capabilities.admin_enabled) {
        throw BusinessError(Rejection::NotFound, "Not found.");
    }
    auto tok = req.cookie(capabilities.session_cookie_name());
    auto dig_opt = tok ? reuse_session_token_digest_384(*tok) : std::nullopt;
    if (!dig_opt) {
        throw BusinessError(Rejection::Unauthorized, "Administrator authentication required.");
    }
    ParsedAdminPrecheck out{*dig_opt, {}};
    if (auto perm = req.header(wire::headers::AdminPermissionSession); perm && !perm->empty()) {
        out.expected_perm = admin_permission_binding(out.digest);
        if (perm->size() != out.expected_perm.size() || !crypto::fixed_time_equals(as_bytes(*perm), as_bytes(out.expected_perm))) {
            throw BusinessError(Rejection::Forbidden, "Invalid or missing administrator permission session binding.");
        }
    }
    return out;
}

ServerRuntimeContext::CachedAuthResult ServerRuntimeContext::try_reader_cached_nonblocking(
    const http::Request& req) const noexcept {
    auto tok = req.cookie(capabilities.session_cookie_name());
    auto dig_opt = tok ? reuse_session_token_digest_384(*tok) : std::nullopt;
    if (!dig_opt) return {CachedAuthStatus::Hit, std::nullopt};
    if (session_cache) {
        auto cached = session_cache->try_lookup(*dig_opt);
        if (cached.hit) return {CachedAuthStatus::Hit, std::move(cached.actor)};
    }
    return {CachedAuthStatus::Miss, std::nullopt};
}

ServerRuntimeContext::CachedAuthResult ServerRuntimeContext::try_admin_cached_nonblocking(
    const http::Request& req,
    bool require_permission_header) const noexcept {
    if (!capabilities.admin_enabled) {
        return {CachedAuthStatus::NotFound, std::nullopt};
    }
    auto tok = req.cookie(capabilities.session_cookie_name());
    auto dig_opt = tok ? reuse_session_token_digest_384(*tok) : std::nullopt;
    if (!dig_opt) {
        return {CachedAuthStatus::Unauthorized, std::nullopt};
    }
    const auto digest = *dig_opt;
    if (auto perm = req.header(wire::headers::AdminPermissionSession); perm && !perm->empty()) {
        const std::string expected_perm = admin_permission_binding(digest);
        if (perm->size() != expected_perm.size() || !crypto::fixed_time_equals(as_bytes(*perm), as_bytes(expected_perm))) {
            return {CachedAuthStatus::Forbidden, std::nullopt};
        }
    }
    if (!require_permission_header && session_cache) {
        auto cached = session_cache->try_lookup(digest);
        if (cached.hit) {
            if (!cached.actor.has_value() || !cached.actor->is_admin) {
                return {CachedAuthStatus::Unauthorized, std::nullopt};
            }
            return {CachedAuthStatus::Hit, std::move(cached.actor)};
        }
    }
    return {CachedAuthStatus::Miss, std::nullopt};
}

std::optional<AuthenticatedActor> ServerRuntimeContext::optional_reader_pooled(
    const http::Request& req,
    pg::DbClass cls) const {
    auto tok = req.cookie(capabilities.session_cookie_name());
    auto dig_opt = tok ? reuse_session_token_digest_384(*tok) : std::nullopt;
    if (!dig_opt) return std::nullopt;
    if (session_cache) {
        auto cached = session_cache->lookup(*dig_opt);
        if (cached.hit) return cached.actor;
    }
    auto conn = pool.acquire(cls);
    return optional_reader_with_digest(conn.get(), *dig_opt, false);
}

AuthenticatedActor ServerRuntimeContext::require_reader(
    pg::PgConnection& db,
    const http::Request& req) const {
    if (auto a = optional_reader(db, req)) return *a;
    throw BusinessError(Rejection::Unauthorized, "Authentication required.");
}

std::string ServerRuntimeContext::admin_permission_binding(std::span<const std::uint8_t, 48> session_digest) noexcept {
    static constexpr std::string_view kDomain = "FsusBlog v3 administrator permission session";
    static_assert(kDomain.size() + 48 < 112);
    alignas(16) std::array<std::uint8_t, kDomain.size() + 48> buf;
    std::memcpy(buf.data(), kDomain.data(), kDomain.size());
    std::memcpy(buf.data() + kDomain.size(), session_digest.data(), 48);
    const auto h = crypto::Sha384::hash(buf);
    std::string out;
    out.resize_and_overwrite(96, [&](char* dst, std::size_t n) noexcept {
        to_lower_hex_into(dst, h);
        return n;
    });
    return out;
}

namespace {
struct StepUpSqlBundle {
    std::string begin_sql;
    std::string consume_challenge_sql;
    std::string store_proof_sql;
    std::string consume_proof_sql;
};

[[nodiscard]] std::size_t step_up_table_slot(AdminStepUpAction action) {
    switch (action) {
        case AdminStepUpAction::ModerateComment: return 0;
        case AdminStepUpAction::PublishSitePage: return 1;
        case AdminStepUpAction::PublishArticleRollback:
        case AdminStepUpAction::DraftArticleRollback:
        case AdminStepUpAction::ArticleArchive:
        case AdminStepUpAction::RestoreDeletedPublication: return 2;
        case AdminStepUpAction::ActivateAppearance: return 3;
        case AdminStepUpAction::ReviewCommentAppeal: return 4;
        case AdminStepUpAction::ModerateCommentBatch: return 5;
        case AdminStepUpAction::ActivateRootCommentPow: return 6;
        case AdminStepUpAction::RestoreArticleTrash:
        case AdminStepUpAction::PurgeArticleTrash: return 7;
        case AdminStepUpAction::ChangeReaderStatus: return 8;
        case AdminStepUpAction::UpdateSiteConfig: return 9;
        case AdminStepUpAction::RenameAdminHandle: return 10;
    }
    throw BusinessError(Rejection::Invalid, "Unsupported administrator step-up action.");
}

[[nodiscard]] const StepUpSqlBundle& step_up_sql_for(AdminStepUpAction action) {
    static constexpr std::array<std::string_view, 11> kTables = {
        "public.admin_step_up",
        "public.admin_site_page_step_up",
        "public.admin_article_rollback_step_up",
        "public.admin_appearance_step_up",
        "public.comment_appeal_admin_step_up",
        "public.admin_comment_batch_step_up",
        "public.admin_root_comment_pow_step_up",
        "public.admin_article_trash_step_up",
        "public.admin_reader_governance_step_up",
        "public.admin_site_config_step_up",
        "public.admin_handle_step_up",
    };
    static const auto kBundles = [] {
        std::array<StepUpSqlBundle, 11> b{};
        for (std::size_t i = 0; i < kTables.size(); ++i) {
            b[i].begin_sql = std::format(
                "INSERT INTO {} (digest, principal_id, session_digest, generation, action, body_digest, options, expires_at, kind) "
                "VALUES ($1, $2, $3, $4, $5, $6, $7, pg_catalog.clock_timestamp() + interval '120 seconds', 1) "
                "ON CONFLICT (session_digest, kind) DO UPDATE SET "
                "digest = EXCLUDED.digest, action = EXCLUDED.action, body_digest = EXCLUDED.body_digest, "
                "options = EXCLUDED.options, expires_at = EXCLUDED.expires_at",
                kTables[i]);
            b[i].consume_challenge_sql = std::format(
                "DELETE FROM {} WHERE digest = $1 AND principal_id = $2 AND session_digest = $3 "
                "AND generation = $4 AND kind = 1 AND action = $5 AND expires_at > pg_catalog.clock_timestamp() "
                "RETURNING options, body_digest",
                kTables[i]);
            b[i].store_proof_sql = std::format(
                "INSERT INTO {} (digest, principal_id, session_digest, generation, action, body_digest, options, expires_at, kind) "
                "VALUES ($1, $2, $3, $4, $5, $6, NULL, pg_catalog.clock_timestamp() + interval '45 seconds', 2) "
                "ON CONFLICT (session_digest, kind) DO UPDATE SET "
                "digest = EXCLUDED.digest, action = EXCLUDED.action, body_digest = EXCLUDED.body_digest, "
                "options = NULL, expires_at = EXCLUDED.expires_at",
                kTables[i]);
            b[i].consume_proof_sql = std::format(
                "DELETE FROM {} WHERE digest = $1 AND principal_id = $2 AND session_digest = $3 "
                "AND generation = $4 AND kind = 2 AND action = $5 AND body_digest = $6 "
                "AND expires_at > pg_catalog.clock_timestamp()",
                kTables[i]);
        }
        return b;
    }();
    return kBundles[step_up_table_slot(action)];
}
} // namespace

std::string_view ServerRuntimeContext::admin_step_up_table(AdminStepUpAction action) {
    switch (action) {
        case AdminStepUpAction::ModerateComment: return "public.admin_step_up";
        case AdminStepUpAction::PublishSitePage: return "public.admin_site_page_step_up";
        case AdminStepUpAction::PublishArticleRollback:
        case AdminStepUpAction::DraftArticleRollback:
        case AdminStepUpAction::ArticleArchive:
        case AdminStepUpAction::RestoreDeletedPublication:
            return "public.admin_article_rollback_step_up";
        case AdminStepUpAction::ActivateAppearance: return "public.admin_appearance_step_up";
        case AdminStepUpAction::ReviewCommentAppeal: return "public.comment_appeal_admin_step_up";
        case AdminStepUpAction::ModerateCommentBatch: return "public.admin_comment_batch_step_up";
        case AdminStepUpAction::ActivateRootCommentPow: return "public.admin_root_comment_pow_step_up";
        case AdminStepUpAction::RestoreArticleTrash:
        case AdminStepUpAction::PurgeArticleTrash:
            return "public.admin_article_trash_step_up";
        case AdminStepUpAction::ChangeReaderStatus: return "public.admin_reader_governance_step_up";
        case AdminStepUpAction::UpdateSiteConfig: return "public.admin_site_config_step_up";
        case AdminStepUpAction::RenameAdminHandle: return "public.admin_handle_step_up";
    }
    throw BusinessError(Rejection::Invalid, "Unsupported administrator step-up action.");
}

std::vector<std::uint8_t> ServerRuntimeContext::begin_admin_step_up(
    pg::PgConnection& db,
    const AuthenticatedActor& admin,
    AdminStepUpAction action,
    std::span<const std::uint8_t, 48> body_digest) const {
    if (!capabilities.passkey_rp_id || !capabilities.passkey_origin) {
        throw BusinessError(Rejection::NotFound, "Administrator Passkey verification is not configured.");
    }
    auto crows = db.query_args(
        "SELECT credential_id FROM public.passkey_credential WHERE user_id = $1 ORDER BY created_at ASC, credential_id ASC",
        admin.uuid);
    if (crows.empty()) {
        throw BusinessError(Rejection::Unauthorized, "Administrator Passkey credential is required for step-up.");
    }
    std::vector<std::vector<std::uint8_t>> allowed;
    allowed.reserve(crows.rows.size());
    for (const auto& r : crows.rows) allowed.push_back(r[0].as_bytes());

    std::array<std::uint8_t, 32> challenge{};
    std::array<std::uint8_t, 32> tok_raw{};
    drbg::fill_random(challenge);
    drbg::fill_random(tok_raw);
    std::string state_tok = base64url_encode(tok_raw);
    auto tok_dig = crypto::Sha384::hash(tok_raw);
    sec::secure_zero(tok_raw);

    std::string opts_json = json::stringify(json::obj(
        "challenge", base64url_encode(challenge),
        "rpId", *capabilities.passkey_rp_id));

    db.execute_args(step_up_sql_for(action).begin_sql,
        tok_dig, admin.uuid, admin.token_digest, admin.generation, static_cast<std::int32_t>(action), body_digest, opts_json);

    return contracts::encode_passkey_login_begin_frame(state_tok, 60000, *capabilities.passkey_rp_id, challenge, allowed);
}

std::vector<std::uint8_t> ServerRuntimeContext::complete_admin_step_up(
    pg::PgConnection& db,
    const AuthenticatedActor& admin,
    AdminStepUpAction action,
    const contracts::PasskeyLoginCompleteInput& assertion,
    const http::Request* req) const {
    if (!capabilities.passkey_rp_id || !capabilities.passkey_origin) {
        throw BusinessError(Rejection::NotFound, "Administrator Passkey verification is not configured.");
    }
    if (assertion.remember_me) {
        throw BusinessError(Rejection::Unauthorized, "Administrator step-up does not allow persistent login.");
    }
    auto state_raw = base64url_decode(assertion.state_token);
    if (!state_raw || state_raw->size() != 32) {
        throw BusinessError(Rejection::Unauthorized, "Administrator step-up challenge is invalid.");
    }
    auto state_dig = crypto::Sha384::hash(*state_raw);
    sec::secure_zero(*state_raw);

    const auto& step_sql = step_up_sql_for(action);
    auto ch_rows = db.query_args(step_sql.consume_challenge_sql,
        state_dig, admin.uuid, admin.token_digest, admin.generation, static_cast<std::int32_t>(action));
    if (ch_rows.empty()) {
        throw BusinessError(Rejection::Unauthorized, "Administrator step-up challenge expired or mismatched.");
    }
    auto opts_val = json::parse(ch_rows[0][0].as_str());
    auto ch_b64 = opts_val ? opts_val->find("challenge") : nullptr;
    auto expected_challenge = ch_b64 ? base64url_decode(ch_b64->as_str()) : std::nullopt;
    auto body_digest = ch_rows[0][1].as_bytes();
    if (!expected_challenge || body_digest.size() != 48) {
        throw BusinessError(Rejection::Unauthorized, "Corrupt administrator step-up challenge.");
    }

    auto cred_rows = db.query_args("SELECT public_key, sign_count FROM public.passkey_credential "
        "WHERE credential_id = $1 AND user_id = $2 FOR UPDATE",
        assertion.raw_id, admin.uuid);
    if (cred_rows.empty()) {
        throw BusinessError(Rejection::Unauthorized, "Administrator Passkey credential mismatch.");
    }
    auto ver = crypto::verify_webauthn_assertion(
        *capabilities.passkey_rp_id,
        *capabilities.passkey_origin,
        *expected_challenge,
        cred_rows[0][0].as_bytes(),
        static_cast<std::uint32_t>(cred_rows[0][1].as_i64()),
        assertion.authenticator_data,
        assertion.client_data_json,
        assertion.signature,
        true);
    if (!ver) {
        throw BusinessError(Rejection::Unauthorized, "Administrator Passkey step-up assertion failed.");
    }
    if (req != nullptr) {
        (void)verify_bound_device_pq_signature(db, admin.uuid, *req, assertion.state_token);
    }
    db.execute_args("UPDATE public.passkey_credential SET sign_count = $1, backed_up = $2, last_used_at = pg_catalog.clock_timestamp() WHERE credential_id = $3",
        static_cast<std::int64_t>(ver->sign_count), ver->backup_state, assertion.raw_id);

    std::array<std::uint8_t, 32> proof_raw{};
    drbg::fill_random(proof_raw);
    std::string proof_tok = base64url_encode(proof_raw);
    auto proof_dig = crypto::Sha384::hash(proof_raw);
    sec::secure_zero(proof_raw);
    db.execute_args(step_sql.store_proof_sql,
        proof_dig, admin.uuid, admin.token_digest, admin.generation, static_cast<std::int32_t>(action), body_digest);
    return contracts::encode_mfa_challenge_result_frame(true, "admin-sensitive", proof_tok);
}

bool ServerRuntimeContext::consume_admin_step_up_proof(
    pg::PgConnection& db,
    const AuthenticatedActor& admin,
    AdminStepUpAction action,
    std::optional<std::string_view> proof_header,
    std::span<const std::uint8_t, 48> body_digest) const {
    if (!proof_header || proof_header->empty()) return false;
    auto raw = base64url_decode(*proof_header);
    if (!raw || raw->size() != 32) return false;
    auto proof_dig = crypto::Sha384::hash(*raw);
    sec::secure_zero(*raw);
    return db.execute_args(step_up_sql_for(action).consume_proof_sql,
        proof_dig, admin.uuid, admin.token_digest, admin.generation, static_cast<std::int32_t>(action), body_digest) == 1;
}

AuthenticatedActor ServerRuntimeContext::require_admin_with_digest(
    pg::PgConnection& db,
    const std::array<std::uint8_t, 48>& digest,
    std::string expected_perm,
    bool require_permission_header,
    bool check_cache) const {
    if (check_cache && !require_permission_header && session_cache) {
        auto cached = session_cache->lookup(digest);
        if (cached.hit) {
            if (!cached.actor.has_value() || !cached.actor->is_admin) {
                throw BusinessError(Rejection::Unauthorized, "Administrator session invalid or expired.");
            }
            return *cached.actor;
        }
    }

    if (expected_perm.empty()) expected_perm = admin_permission_binding(digest);

    std::optional<AuthenticatedActor> found;
    (void)db.query_each_args(
        "SELECT u.id, u.name, u.generation, s.expires_at, COALESCE(ps.account_id, 0), s.totp_verified_at, "
        "       sr.family_id, sr.idle_expires_at, s.device_pq_id "
        "FROM public.user_session s "
        "JOIN public.blog_user u ON u.id = s.user_id "
        "LEFT JOIN public.passkey_subject ps ON ps.user_id = u.id "
        "LEFT JOIN public.site_session_refresh sr ON sr.access_digest = s.digest AND sr.idle_expires_at > pg_catalog.clock_timestamp() "
        "WHERE s.digest = $1 AND u.enabled AND u.role = 'admin' AND s.generation = u.generation "
        "  AND s.expires_at > pg_catalog.clock_timestamp()",
        [&](const pg::PgRowView& rv) {
            if (found.has_value() || rv.size() < 9) return;
            AuthenticatedActor actor;
            actor.uuid = rv.as_uuid(0);
            actor.handle_or_name = rv.as_str(1);
            actor.generation = rv.as_i64(2);
            actor.expires_at_ms = rv.as_unix_ms(3);
            actor.account_id = rv.as_i32(4);
            if (!rv.is_null(5)) actor.totp_verified_at_ms = rv.as_unix_ms(5);
            if (!rv.is_null(6)) {
                actor.refresh_family_id = rv.as_uuid(6);
                actor.refresh_idle_expires_at_ms = rv.as_unix_ms(7);
            }
            if (!rv.is_null(8)) actor.device_pq_id = rv.as_uuid(8);
            actor.is_admin = true;
            actor.token_digest = digest;
            actor.session_id_hex = to_lower_hex(digest);
            actor.permission_session = std::move(expected_perm);
            found.emplace(std::move(actor));
        },
        digest);
    if (!found.has_value()) {
        throw BusinessError(Rejection::Unauthorized, "Administrator session invalid or expired.");
    }
    if (session_cache) session_cache->store_positive(digest, *found, 5000);
    if (admin_session_digests) admin_session_digests->mark_active(digest);
    return std::move(*found);
}

AuthenticatedActor ServerRuntimeContext::require_admin(
    pg::PgConnection& db,
    const http::Request& req,
    bool require_permission_header) const {
    auto pre = precheck_admin_request(req);
    return require_admin_with_digest(db, pre.digest, std::move(pre.expected_perm), require_permission_header, true);
}

AuthenticatedActor ServerRuntimeContext::require_admin_pooled(
    const http::Request& req,
    bool require_permission_header,
    pg::DbClass cls) const {
    auto pre = precheck_admin_request(req);
    if (!require_permission_header && session_cache) {
        auto cached = session_cache->lookup(pre.digest);
        if (cached.hit) {
            if (!cached.actor.has_value() || !cached.actor->is_admin) {
                throw BusinessError(Rejection::Unauthorized, "Administrator session invalid or expired.");
            }
            return *cached.actor;
        }
    }
    auto conn = pool.acquire(cls);
    return require_admin_with_digest(conn.get(), pre.digest, std::move(pre.expected_perm), require_permission_header, false);
}

http::Response ServerRuntimeContext::issue_scoped_pow(
    const http::Request& req,
    std::string_view scope_key,
    std::int32_t ttl_seconds) const {
    std::array<std::uint8_t, 16> salt_raw{};
    drbg::fill_random(salt_raw);
    char salt_hex_buf[32];
    to_lower_hex_into(salt_hex_buf, salt_raw);
    const std::string_view salt_hex(salt_hex_buf, 32);
    const std::int32_t diff = static_cast<std::int32_t>(wire::limits::PowChallengeDifficulty);
    const std::int64_t ts_ms = unix_ms_now();
    std::string_view client_nonce;
    if (auto cn = req.header(wire::headers::PowClientNonce); cn && !cn->empty()) {
        if (cn->size() != 32) {
            throw BusinessError(Rejection::Invalid, "Invalid proof-of-work client nonce.");
        }
        for (char c : *cn) {
            bool hex = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
            if (!hex) throw BusinessError(Rejection::Invalid, "Invalid proof-of-work client nonce.");
        }
        client_nonce = *cn;
    }
    char msg_buf[256];
    std::string msg_heap;
    std::string_view msg;
    const std::size_t est = scope_key.size() + 32 + client_nonce.size() + 48;
    if (est <= sizeof(msg_buf)) [[likely]] {
        char* p = msg_buf;
        std::memcpy(p, scope_key.data(), scope_key.size()); p += scope_key.size();
        *p++ = '|';
        std::memcpy(p, salt_hex.data(), 32); p += 32;
        *p++ = '|';
        p = std::to_chars(p, msg_buf + sizeof(msg_buf), diff).ptr;
        *p++ = '|';
        p = std::to_chars(p, msg_buf + sizeof(msg_buf), ts_ms).ptr;
        *p++ = '|';
        p = std::to_chars(p, msg_buf + sizeof(msg_buf), ttl_seconds).ptr;
        *p++ = '|';
        if (!client_nonce.empty()) {
            std::memcpy(p, client_nonce.data(), client_nonce.size());
            p += client_nonce.size();
        }
        msg = std::string_view(msg_buf, static_cast<std::size_t>(p - msg_buf));
    } else {
        msg_heap = std::format("{}|{}|{}|{}|{}|{}", scope_key, salt_hex, diff, ts_ms, ttl_seconds, client_nonce);
        msg = msg_heap;
    }
    auto sig = crypto::hmac_sha384(pow_hmac_key, std::span<const std::uint8_t>(
        reinterpret_cast<const std::uint8_t*>(msg.data()), msg.size()));
    std::string sig_b64url = base64url_encode(sig); // 64-char base64url HMAC-SHA384
    auto frame = contracts::encode_pow_challenge_frame(salt_hex, diff, ts_ms, sig_b64url);
    auto resp = http::Response::aeds_owned(std::move(frame));
    resp.set_no_store();
    return resp;
}

std::array<std::uint8_t, 48> ServerRuntimeContext::verify_scoped_pow_digest(
    const http::Request& req,
    std::string_view scope_key,
    std::int32_t ttl_seconds) const {
    auto hdr = req.header(wire::headers::PowProof);
    if (!hdr || hdr->empty()) {
        throw BusinessError(428, "Proof of work is required.", "pow_required");
    }
    auto proof = contracts::decode_pow_proof_header(*hdr);
    if (proof.difficulty < static_cast<std::int32_t>(wire::limits::PowChallengeDifficulty)) {
        throw BusinessError(Rejection::Invalid, "Proof-of-work difficulty is insufficient.");
    }
    const std::int64_t now_ms = unix_ms_now();
    if (now_ms < proof.timestamp_ms - 5000 ||
        now_ms - proof.timestamp_ms > static_cast<std::int64_t>(ttl_seconds) * 1000LL) {
        throw BusinessError(Rejection::Invalid, "Proof-of-work challenge expired.");
    }
    std::array<std::uint8_t, 48> actual_sig{};
    std::size_t sig_len = 0;
    bool have_sig = base64_decode_into(proof.signature, actual_sig, sig_len, true, false) && sig_len == 48;
    if (!have_sig) {
        if (auto hex_sig = from_hex(proof.signature, true); hex_sig && hex_sig->size() == 48) {
            std::memcpy(actual_sig.data(), hex_sig->data(), 48);
            have_sig = true;
        }
    }
    if (!have_sig) {
        throw BusinessError(Rejection::Invalid, "Invalid proof-of-work signature.");
    }

    auto format_pow_msg = [&](char* stack_buf, std::size_t cap, std::string& heap_buf, std::string_view cnonce) -> std::string_view {
        const std::size_t est = scope_key.size() + proof.salt.size() + cnonce.size() + 48;
        if (est <= cap) [[likely]] {
            char* p = stack_buf;
            std::memcpy(p, scope_key.data(), scope_key.size()); p += scope_key.size();
            *p++ = '|';
            std::memcpy(p, proof.salt.data(), proof.salt.size()); p += proof.salt.size();
            *p++ = '|';
            p = std::to_chars(p, stack_buf + cap, proof.difficulty).ptr;
            *p++ = '|';
            p = std::to_chars(p, stack_buf + cap, proof.timestamp_ms).ptr;
            *p++ = '|';
            p = std::to_chars(p, stack_buf + cap, ttl_seconds).ptr;
            *p++ = '|';
            if (!cnonce.empty()) {
                std::memcpy(p, cnonce.data(), cnonce.size());
                p += cnonce.size();
            }
            return std::string_view(stack_buf, static_cast<std::size_t>(p - stack_buf));
        }
        heap_buf = std::format("{}|{}|{}|{}|{}|{}", scope_key, proof.salt, proof.difficulty, proof.timestamp_ms, ttl_seconds, cnonce);
        return heap_buf;
    };

    char msg_buf[256];
    std::string msg_heap;
    const std::string_view bound_msg = format_pow_msg(msg_buf, sizeof(msg_buf), msg_heap, proof.client_nonce);
    auto bound_sig = crypto::hmac_sha384(pow_hmac_key, as_bytes(bound_msg));
    bool sig_ok = crypto::fixed_time_equals(actual_sig, bound_sig);
    if (!sig_ok && !proof.client_nonce.empty()) {
        const std::string_view unbound_msg = format_pow_msg(msg_buf, sizeof(msg_buf), msg_heap, {});
        auto unbound_sig = crypto::hmac_sha384(pow_hmac_key, as_bytes(unbound_msg));
        sig_ok = crypto::fixed_time_equals(actual_sig, unbound_sig);
    }
    if (!sig_ok) {
        throw BusinessError(Rejection::Invalid, "Invalid proof-of-work signature.");
    }

    auto hash_work_input = [&](bool with_colons) -> std::array<std::uint8_t, 48> {
        const std::size_t needed = proof.salt.size() + proof.nonce.size() +
            (with_colons ? (1 + (proof.client_nonce.empty() ? 0 : (1 + proof.client_nonce.size()))) : 0);
        if (needed <= sizeof(msg_buf)) [[likely]] {
            char* p = msg_buf;
            std::memcpy(p, proof.salt.data(), proof.salt.size()); p += proof.salt.size();
            if (with_colons) *p++ = ':';
            std::memcpy(p, proof.nonce.data(), proof.nonce.size()); p += proof.nonce.size();
            if (with_colons && !proof.client_nonce.empty()) {
                *p++ = ':';
                std::memcpy(p, proof.client_nonce.data(), proof.client_nonce.size());
                p += proof.client_nonce.size();
            }
            return crypto::Sha384::hash(std::span<const std::uint8_t>(
                reinterpret_cast<const std::uint8_t*>(msg_buf), static_cast<std::size_t>(p - msg_buf)));
        }
        std::string tmp;
        tmp.reserve(needed);
        tmp.append(proof.salt);
        if (with_colons) tmp.push_back(':');
        tmp.append(proof.nonce);
        if (with_colons && !proof.client_nonce.empty()) { tmp.push_back(':'); tmp.append(proof.client_nonce); }
        return crypto::Sha384::hash(tmp);
    };

    if (!crypto::verify_leading_zero_bits_384(hash_work_input(true), static_cast<std::uint32_t>(proof.difficulty))) {
        if (!crypto::verify_leading_zero_bits_384(hash_work_input(false), static_cast<std::uint32_t>(proof.difficulty))) {
            throw BusinessError(Rejection::Invalid, "Proof-of-work solution is invalid.");
        }
    }

    std::array<std::uint8_t, 48> replay_digest{};
    if (scope_key.size() + 1 + proof.salt.size() <= sizeof(msg_buf)) [[likely]] {
        char* p = msg_buf;
        std::memcpy(p, scope_key.data(), scope_key.size()); p += scope_key.size();
        *p++ = '|';
        std::memcpy(p, proof.salt.data(), proof.salt.size()); p += proof.salt.size();
        replay_digest = crypto::Sha384::hash(std::span<const std::uint8_t>(
            reinterpret_cast<const std::uint8_t*>(msg_buf), static_cast<std::size_t>(p - msg_buf)));
    } else {
        replay_digest = crypto::Sha384::hash(std::format("{}|{}", scope_key, proof.salt));
    }
    return replay_digest;
}

void ServerRuntimeContext::verify_and_consume_scoped_pow(
    pg::PgConnection& db,
    const http::Request& req,
    std::string_view scope_key,
    std::int32_t ttl_seconds) const {
    const auto replay_digest = verify_scoped_pow_digest(req, scope_key, ttl_seconds);
    if (db.execute_args(
            "INSERT INTO public.scoped_pow_consumed (digest, expires_at) "
            "VALUES ($1, pg_catalog.clock_timestamp() + interval '10 minutes') ON CONFLICT DO NOTHING",
            replay_digest) == 0) {
        throw BusinessError(Rejection::Conflict, "Proof-of-work challenge was already consumed.");
    }
}

void ServerRuntimeContext::init_security_providers() {
    auto kr = std::make_shared<keystore::MasterKeyring>();
    kr->load_from_environment();
    master_keyring = kr;

    // Initialize HFT pre-expanded local ML-DSA-65 OR PKCS#11 v3.2 HSM signer once at startup
    if (capabilities.native_v2_signing_enabled) {
        auto signer = std::make_shared<keystore::PqSigningProvider>();
        const std::string key_id = capabilities.current_signing_key_id.empty() ? "key-v1" : capabilities.current_signing_key_id;
        if (!capabilities.pkcs11_module_path.empty()) {
            pkcs11::Pkcs11Config pcfg{
                .module_path = capabilities.pkcs11_module_path,
                .slot_id = static_cast<pkcs11::CK_SLOT_ID>(capabilities.pkcs11_slot),
                .pin_file = capabilities.pkcs11_pin_file,
                .key_label = capabilities.pkcs11_key_label.empty() ? key_id : capabilities.pkcs11_key_label,
            };
            signer->init_pkcs11(key_id, pcfg);
        } else if (!capabilities.native_v2_private_key_file.empty()) {
            signer->init_local_file(key_id, capabilities.native_v2_private_key_file, kr->has_primary_kek() ? kr.get() : nullptr);
        }
        if (signer->ready()) {
            pq_signer = std::move(signer);
        }
    }

    // Load pinned ML-DSA-65 trust store for .fstheme/.fsfont & extensions
    {
        std::vector<keystore::PinnedMlDsa65Key> pinned;
        if (!capabilities.appearance_trust_keys.empty()) {
            pinned = keystore::parse_pinned_mldsa65_keys(capabilities.appearance_trust_keys);
        }
        // Also merge pinned keys from extensions/registry.json if present
        std::string ext_root = sys::getenv_opt("FSUSBLOG_EXTENSIONS_DIR").value_or("");
        if (ext_root.empty() && !capabilities.data_dir.empty()) ext_root = capabilities.data_dir + "/extensions";
        if (!ext_root.empty() && sys::stat_path(ext_root + "/registry.json").is_regular) {
            try {
                auto dir = sys::DirFd::open_dir(ext_root, false, false);
                auto raw = dir.open_readonly_no_follow("registry.json").read_all(4 * 1024 * 1024);
                if (auto doc = json::parse(raw); doc && doc->is_object()) {
                    if (auto* tk = doc->find("trustedKeys"); tk && tk->is_array()) {
                        auto extra = keystore::parse_pinned_mldsa65_keys(json::stringify(*tk));
                        for (auto& k : extra) pinned.push_back(std::move(k));
                    }
                }
            } catch (...) {}
        }
        appearance_trust_store = std::make_shared<const std::vector<keystore::PinnedMlDsa65Key>>(std::move(pinned));
    }

    // Derive persistent 48-byte audit HMAC-SHA384 key (NEVER ephemeral cursor_key!)
    if (capabilities.audit_hmac_key) {
        persistent_audit_key = *capabilities.audit_hmac_key;
    } else if (kr->has_primary_kek()) {
        auto sub = kr->derive_subkey_48("fsus:audit-hmac:v3");
        std::memcpy(persistent_audit_key.data(), sub.data(), 48);
    } else if (capabilities.subscription_hmac_key && !capabilities.subscription_hmac_key->empty()) {
        auto derived = crypto::hkdf_sha384(*capabilities.subscription_hmac_key, as_bytes("fsus:subkey:v3"), as_bytes("fsus:audit-hmac:v3"), 48);
        std::memcpy(persistent_audit_key.data(), derived.data(), 48);
        sec::secure_zero(derived);
    } else if (capabilities.totp_key) {
        auto derived = crypto::hkdf_sha384(*capabilities.totp_key, as_bytes("fsus:subkey:v3"), as_bytes("fsus:audit-hmac:v3"), 48);
        std::memcpy(persistent_audit_key.data(), derived.data(), 48);
        sec::secure_zero(derived);
    } else if (capabilities.recovery_key_pepper) {
        auto derived = crypto::hkdf_sha384(*capabilities.recovery_key_pepper, as_bytes("fsus:subkey:v3"), as_bytes("fsus:audit-hmac:v3"), 48);
        std::memcpy(persistent_audit_key.data(), derived.data(), 48);
        sec::secure_zero(derived);
    } else {
        auto derived = crypto::hkdf_sha384(as_bytes(capabilities.db_connection_string), as_bytes("fsus:dev-fallback:v3"), as_bytes("fsus:audit-hmac:v3"), 48);
        std::memcpy(persistent_audit_key.data(), derived.data(), 48);
        sec::secure_zero(derived);
    }

    security_providers_initialized = true;
}

std::shared_ptr<const keystore::PqSigningProvider> ServerRuntimeContext::get_pq_signer() const {
    if (pq_signer && pq_signer->ready()) return pq_signer;
    if (!capabilities.native_v2_signing_enabled) return nullptr;
    // Lazy initialization for direct test harnesses that construct ServerRuntimeContext without server_main
    const_cast<ServerRuntimeContext*>(this)->init_security_providers();
    return pq_signer;
}

std::span<const std::uint8_t, 48> ServerRuntimeContext::audit_hmac_key() const noexcept {
    if (!security_providers_initialized) {
        try { const_cast<ServerRuntimeContext*>(this)->init_security_providers(); } catch (...) {}
    }
    return persistent_audit_key;
}

std::shared_ptr<const std::vector<keystore::PinnedMlDsa65Key>> ServerRuntimeContext::get_appearance_trust_store() const {
    if (!security_providers_initialized) {
        try { const_cast<ServerRuntimeContext*>(this)->init_security_providers(); } catch (...) {}
    }
    return appearance_trust_store;
}

std::vector<std::uint8_t> ServerRuntimeContext::seal_secret_envelope(
    std::span<const std::uint8_t> plaintext,
    std::string_view aad) const {
    if (!security_providers_initialized) {
        const_cast<ServerRuntimeContext*>(this)->init_security_providers();
    }
    if (master_keyring && master_keyring->has_primary_kek()) {
        return master_keyring->seal(plaintext, as_bytes(aad));
    }
    std::array<std::uint8_t, 32> kek{};
    if (capabilities.totp_key) {
        kek = *capabilities.totp_key;
    } else {
        auto derived = crypto::hkdf_sha384(persistent_audit_key, as_bytes("fsus:secret-envelope:v3"), as_bytes("kek-aes256"), 32);
        std::memcpy(kek.data(), derived.data(), 32);
        sec::secure_zero(derived);
    }
    auto env = pqc::envelope_v3_seal("local-fallback-v1", kek, plaintext, as_bytes(aad));
    sec::secure_zero(kek);
    return env;
}

std::optional<std::vector<std::uint8_t>> ServerRuntimeContext::open_secret_envelope(
    std::span<const std::uint8_t> envelope,
    std::string_view aad) const {
    if (!security_providers_initialized) {
        const_cast<ServerRuntimeContext*>(this)->init_security_providers();
    }
    if (master_keyring && master_keyring->has_primary_kek()) {
        if (auto opened = master_keyring->open(envelope, as_bytes(aad))) {
            return opened;
        }
    }
    std::array<std::uint8_t, 32> kek{};
    if (capabilities.totp_key) {
        kek = *capabilities.totp_key;
    } else {
        auto derived = crypto::hkdf_sha384(persistent_audit_key, as_bytes("fsus:secret-envelope:v3"), as_bytes("kek-aes256"), 32);
        std::memcpy(kek.data(), derived.data(), 32);
        sec::secure_zero(derived);
    }
    auto res = pqc::envelope_v3_open_single("local-fallback-v1", kek, envelope, as_bytes(aad));
    sec::secure_zero(kek);
    return res;
}

std::optional<Uuid> ServerRuntimeContext::verify_bound_device_pq_signature(
    pg::PgConnection& db,
    const Uuid& user_id,
    const http::Request& req,
    std::string_view challenge_binding) const {
    auto active_keys = db.query_args(
        "SELECT device_id, public_key FROM public.passkey_device_pq_key "
        "WHERE user_id = $1 AND revoked_at IS NULL",
        user_id);

    auto id_hdr = req.header(wire::headers::DevicePqId);
    auto sig_hdr = req.header(wire::headers::DevicePqSig);
    const bool has_headers = (id_hdr && !id_hdr->empty()) || (sig_hdr && !sig_hdr->empty());

    if (active_keys.empty()) {
        if (has_headers) {
            throw BusinessError(Rejection::Unauthorized, "No active bound post-quantum device key exists for this account.");
        }
        return std::nullopt;
    }

    if (!id_hdr || id_hdr->empty() || !sig_hdr || sig_hdr->empty()) {
        throw BusinessError(Rejection::Unauthorized, "Post-quantum device signature headers are required for this account.");
    }
    auto dev_id = Uuid::parse(*id_hdr);
    if (!dev_id || dev_id->is_empty()) {
        throw BusinessError(Rejection::Unauthorized, "Invalid post-quantum device key identifier.");
    }
    auto sig_bytes = base64url_decode(*sig_hdr);
    if (!sig_bytes || sig_bytes->size() != pqc::kMlDsa65SigBytes) {
        throw BusinessError(Rejection::Unauthorized, "Invalid post-quantum device signature encoding.");
    }

    std::optional<std::vector<std::uint8_t>> matched_pk;
    for (const auto& r : active_keys.rows) {
        if (r[0].as_uuid() == *dev_id) {
            matched_pk = r[1].as_bytes();
            break;
        }
    }
    if (!matched_pk || matched_pk->size() != pqc::kMlDsa65PkBytes) {
        throw BusinessError(Rejection::Unauthorized, "Bound post-quantum device key not found or revoked.");
    }

    std::span<const std::uint8_t, pqc::kMlDsa65PkBytes> pk_span(matched_pk->data(), pqc::kMlDsa65PkBytes);
    std::span<const std::uint8_t, pqc::kMlDsa65SigBytes> sig_span(sig_bytes->data(), pqc::kMlDsa65SigBytes);
    if (!pqc::ml_dsa_65_verify(pk_span, as_bytes(challenge_binding), sig_span, as_bytes("fsus:device-pq:v1"))) {
        throw BusinessError(Rejection::Unauthorized, "Post-quantum device signature verification failed.");
    }
    db.execute_args("UPDATE public.passkey_device_pq_key SET last_used_at = pg_catalog.clock_timestamp() WHERE device_id = $1", *dev_id);
    return *dev_id;
}

} // namespace fsus::server
