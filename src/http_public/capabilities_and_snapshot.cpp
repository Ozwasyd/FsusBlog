module fsus.server.context;

import std;
import fsus.types;
import fsus.sys;
import fsus.crypto;
import fsus.json;
import fsus.markdown;
import fsus.aeds;
import fsus.contracts;
import fsus.pg;
import fsus.http;

namespace fsus::server {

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

[[nodiscard]] std::string xml_escape(std::string_view raw) {
    return http::html_escape(raw);
}

[[nodiscard]] std::string format_rfc3339(std::int64_t unix_ms) {
    return format_iso8601_utc(unix_ms);
}

[[nodiscard]] std::string format_rfc2822(std::int64_t unix_ms) {
    auto sec = std::chrono::floor<std::chrono::seconds>(std::chrono::milliseconds{unix_ms});
    std::chrono::sys_seconds tp{sec};
    return std::format("{:%a, %d %b %Y %H:%M:%S +0000}", tp);
}

[[nodiscard]] std::vector<std::uint8_t> str_to_bytes(std::string_view s) {
    return std::vector<std::uint8_t>(reinterpret_cast<const std::uint8_t*>(s.data()),
                                     reinterpret_cast<const std::uint8_t*>(s.data()) + s.size());
}

[[nodiscard]] bool table_exists(pg::PgConnection& db, std::string_view relname) {
    std::array<pg::PgParam, 1> p = {pg::PgParam::text(relname)};
    auto c = db.scalar(
        "SELECT EXISTS (SELECT 1 FROM pg_catalog.pg_class c "
        "JOIN pg_catalog.pg_namespace n ON n.oid = c.relnamespace "
        "WHERE n.nspname = 'public' AND c.relname = $1 AND c.relkind = 'r')",
        p);
    return c && c->as_bool();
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

    if (auto adm = sys::getenv_opt("FSUSBLOG_ADMIN_ORIGIN"); adm && !adm->empty()) {
        auto ao = parse_origin_strict(*adm, "FSUSBLOG_ADMIN_ORIGIN");
        caps.admin_origin = ao.normalized;
        caps.admin_scheme = ao.scheme;
        caps.admin_authority = ao.authority;
        caps.admin_rp_id = ao.host_only;
        caps.admin_enabled = true;
    } else {
        caps.admin_enabled = parse_env_bool("FSUSBLOG_ADMIN_ENABLED", true);
        if (caps.admin_enabled && caps.passkey_rp_id.has_value()) {
            caps.admin_rp_id = caps.passkey_rp_id;
        }
    }

    caps.data_dir = sys::getenv_opt("FSUSBLOG_DATA_DIR").value_or("data");
    caps.private_media_root = sys::getenv_opt("FSUSBLOG_PRIVATE_MEDIA_ROOT").value_or(caps.data_dir + "/private-media");
    caps.public_media_root = sys::getenv_opt("FSUSBLOG_PUBLIC_MEDIA_ROOT").value_or(caps.data_dir + "/public-media");
    caps.site_pages_dir = sys::getenv_opt("FSUSBLOG_SITE_PAGES_DIR").value_or("");
    caps.appearance_root = sys::getenv_opt("FSUSBLOG_APPEARANCE_ROOT").value_or("");
    caps.web_dist_dir = sys::getenv_opt("FSUSBLOG_WEB_DIST_DIR").value_or("");
    caps.node_id = sys::getenv_opt("FSUSBLOG_NODE_ID").value_or("primary-0");

    caps.trust_loopback_proxy = parse_env_bool("FSUSBLOG_TRUST_LOOPBACK_PROXY", false);
    caps.reader_registration = parse_env_bool("FSUSBLOG_READER_REGISTRATION", true);
    caps.site_persistent_refresh = parse_env_bool("FSUSBLOG_SITE_REFRESH", true);
    caps.local_search_corpus = parse_env_bool("FSUSBLOG_LOCAL_SEARCH_CORPUS", true);
    caps.wide_search_corpus = parse_env_bool("FSUSBLOG_WIDE_SEARCH_CORPUS", true);
    caps.public_hot_articles = parse_env_bool("FSUSBLOG_PUBLIC_HOT_ARTICLES", true);
    caps.article_read_proof = parse_env_bool("FSUSBLOG_ARTICLE_READ_PROOF", true);
    caps.site_traffic = parse_env_bool("FSUSBLOG_SITE_TRAFFIC", true);
    caps.site_traffic_collect = parse_env_bool("FSUSBLOG_SITE_TRAFFIC_COLLECT", false);
    caps.public_comment_submissions = parse_env_bool("FSUSBLOG_PUBLIC_COMMENTS", true);
    caps.signed_in_comment_replies = parse_env_bool("FSUSBLOG_COMMENT_REPLIES", true);
    caps.private_inbox_writes = parse_env_bool("FSUSBLOG_PRIVATE_INBOX_WRITES", true);
    caps.document_export_tasks = parse_env_bool("FSUSBLOG_DOCUMENT_EXPORTS", true);
    caps.private_media_resumable = parse_env_bool("FSUSBLOG_PRIVATE_MEDIA_RESUMABLE", true);
    caps.appearance_activation = !caps.appearance_root.empty();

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
    caps.recovery_key_pepper = read_env_key32_hex("FSUSBLOG_RECOVERY_KEY_PEPPER_HEX");
    if (auto sub_k = read_env_key32_hex("FSUSBLOG_SUBSCRIPTION_HMAC_KEY_HEX")) {
        caps.subscription_hmac_key = std::vector<std::uint8_t>(sub_k->begin(), sub_k->end());
    }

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
            if (const auto* kid = item.find("keyId")) kc.key_id = std::string(kid->as_str());
            if (const auto* pk = item.find("publicKey")) kc.public_key_b64url = std::string(pk->as_str());
            if (const auto* alg = item.find("algorithm")) kc.algorithm = std::string(alg->as_str());
            if (const auto* ver = item.find("version")) kc.version = static_cast<int>(ver->as_i64(1));
            if (const auto* nb = item.find("notBeforeUtc"); nb && nb->is_string()) kc.not_before_utc = std::string(nb->as_str());
            if (const auto* na = item.find("notAfterUtc"); na && na->is_string()) kc.not_after_utc = std::string(na->as_str());
            if (const auto* rv = item.find("revokedAtUtc"); rv && rv->is_string()) kc.revoked_at_utc = std::string(rv->as_str());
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

    return caps;
}

Publications::Publications(const SiteCapabilities& caps, pg::InstanceLease& lease)
    : caps_(caps), lease_(lease) {}

std::shared_ptr<const PublicSnapshot> Publications::rebuild_from_db(pg::PgConnection& db) {
    std::lock_guard rebuild_lk(rebuild_mu_);
    lease_.require_current();

    auto snap = std::make_shared<PublicSnapshot>();
    snap->seo = caps_.baseline_seo;
    snap->compliance = caps_.baseline_compliance;

    std::unordered_map<std::string, std::pair<std::int64_t, std::string>> db_pages;

    {
        pg::PgTransaction tx(db, pg::IsolationLevel::RepeatableRead, true);

        auto max_pub = db.scalar("SELECT COALESCE(MAX(publication_id), 0) FROM public.article_publication");
        auto tax_ep = table_exists(db, "taxonomy_epoch")
                          ? db.scalar("SELECT COALESCE(MAX(revision), 0) FROM public.taxonomy_epoch")
                          : std::nullopt;
        std::int64_t gen = 1 + (max_pub ? max_pub->as_i64() : 0) + (tax_ep ? tax_ep->as_i64() : 0);

        if (table_exists(db, "site_config_override")) {
            auto cfg_rows = db.query(
                "SELECT revision, seo_json, compliance_json "
                "FROM public.site_config_override WHERE singleton");
            if (!cfg_rows.empty()) {
                const auto& r = cfg_rows[0];
                std::int64_t crev = r[0].as_i64();
                gen += crev;
                snap->seo.revision = crev;
                snap->compliance.revision = crev;
                if (!r[1].is_null) {
                    if (auto sj = json::parse(r[1].as_str()); sj && sj->is_object()) {
                        if (const auto* v = sj->find("title"); v && v->is_string() && !v->as_str().empty()) snap->seo.title = std::string(v->as_str());
                        if (const auto* v = sj->find("description"); v && v->is_string()) snap->seo.description = std::string(v->as_str());
                        if (const auto* v = sj->find("keywords"); v && v->is_string()) snap->seo.keywords = std::string(v->as_str());
                        if (const auto* v = sj->find("author"); v && v->is_string()) snap->seo.author = std::string(v->as_str());
                        if (const auto* v = sj->find("ogImage"); v && v->is_string()) snap->seo.og_image = std::string(v->as_str());
                        if (const auto* v = sj->find("faviconSvgUrl"); v && v->is_string()) snap->seo.favicon_svg_url = std::string(v->as_str());
                        if (const auto* v = sj->find("faviconIcoUrl"); v && v->is_string()) snap->seo.favicon_ico_url = std::string(v->as_str());
                        if (const auto* v = sj->find("faviconPngUrl"); v && v->is_string()) snap->seo.favicon_png_url = std::string(v->as_str());
                        if (const auto* v = sj->find("appleTouchIconUrl"); v && v->is_string()) snap->seo.apple_touch_icon_url = std::string(v->as_str());
                        if (const auto* v = sj->find("manifestName"); v && v->is_string() && !v->as_str().empty()) snap->seo.manifest_name = std::string(v->as_str());
                        if (const auto* v = sj->find("manifestShortName"); v && v->is_string() && !v->as_str().empty()) snap->seo.manifest_short_name = std::string(v->as_str());
                        if (const auto* v = sj->find("pwaIcon192Url"); v && v->is_string()) snap->seo.pwa_icon_192_url = std::string(v->as_str());
                        if (const auto* v = sj->find("pwaIcon512Url"); v && v->is_string()) snap->seo.pwa_icon_512_url = std::string(v->as_str());
                        if (const auto* v = sj->find("pwaMaskableIconUrl"); v && v->is_string()) snap->seo.pwa_maskable_icon_url = std::string(v->as_str());
                        if (const auto* v = sj->find("themeColor"); v && v->is_string() && !v->as_str().empty()) snap->seo.theme_color = std::string(v->as_str());
                        if (const auto* v = sj->find("backgroundColor"); v && v->is_string() && !v->as_str().empty()) snap->seo.background_color = std::string(v->as_str());
                        if (const auto* v = sj->find("siteLogoUrl"); v && v->is_string()) snap->seo.site_logo_url = std::string(v->as_str());
                        if (const auto* v = sj->find("siteLogoDarkUrl"); v && v->is_string()) snap->seo.site_logo_dark_url = std::string(v->as_str());
                        if (const auto* v = sj->find("siteWordmarkUrl"); v && v->is_string()) snap->seo.site_wordmark_url = std::string(v->as_str());
                    }
                }
                if (!r[2].is_null) {
                    if (auto cj = json::parse(r[2].as_str()); cj && cj->is_object()) {
                        if (const auto* v = cj->find("enabled"); v && v->is_bool()) snap->compliance.enabled = v->as_bool();
                        if (const auto* v = cj->find("regionMode"); v && v->is_string() && !v->as_str().empty()) snap->compliance.region_mode = std::string(v->as_str());
                        if (const auto* v = cj->find("copyrightStartYear"); v && v->is_number()) snap->compliance.copyright_start_year = static_cast<std::int32_t>(v->as_i64(2026));
                        if (const auto* v = cj->find("copyrightOwner"); v && v->is_string()) snap->compliance.copyright_owner = std::string(v->as_str());
                        if (const auto* v = cj->find("copyrightText"); v && v->is_string()) snap->compliance.copyright_text = std::string(v->as_str());
                        if (const auto* v = cj->find("contentLicenseName"); v && v->is_string()) snap->compliance.content_license_name = std::string(v->as_str());
                        if (const auto* v = cj->find("contentLicenseUrl"); v && v->is_string()) snap->compliance.content_license_url = std::string(v->as_str());
                        if (const auto* v = cj->find("icpRecordNumber"); v && v->is_string()) snap->compliance.icp_record_number = std::string(v->as_str());
                        if (const auto* v = cj->find("icpRecordUrl"); v && v->is_string()) snap->compliance.icp_record_url = std::string(v->as_str());
                        if (const auto* v = cj->find("policeRecordNumber"); v && v->is_string()) snap->compliance.police_record_number = std::string(v->as_str());
                        if (const auto* v = cj->find("policeRecordUrl"); v && v->is_string()) snap->compliance.police_record_url = std::string(v->as_str());
                        if (const auto* v = cj->find("policeBadgeIconUrl"); v && v->is_string()) snap->compliance.police_badge_icon_url = std::string(v->as_str());
                        if (const auto* v = cj->find("operatorName"); v && v->is_string()) snap->compliance.operator_name = std::string(v->as_str());
                        if (const auto* v = cj->find("contactEmail"); v && v->is_string()) snap->compliance.contact_email = std::string(v->as_str());
                    }
                }
            }
        }

        if (table_exists(db, "site_page_content")) {
            auto pg_rows = db.query("SELECT slug, revision, markdown FROM public.site_page_content WHERE revision > 0 AND markdown IS NOT NULL");
            for (const auto& r : pg_rows.rows) {
                std::int64_t prev = r[1].as_i64();
                gen += prev;
                db_pages[r[0].as_str()] = {prev, r[2].as_str()};
            }
        }

        snap->generation = std::max<std::int64_t>(1, gen);
        snap->generation_header = std::to_string(snap->generation);

        bool has_views_tbl = table_exists(db, "article_read_total");
        bool has_pub_cover = table_exists(db, "article_publication_cover") && table_exists(db, "article_publication_media");

        std::string art_sql = std::format(
            "SELECT a.id, ap.revision, ap.publication_id, ap.publication_no, "
            "       ar.title, ar.body, COALESCE(ar.author_summary, ''), "
            "       a.created_at, a.updated_at, ap.published_at, "
            "       COALESCE(arc.category_id, 0), COALESCE(cat.name, ''), "
            "       {}, "
            "       {} "
            "FROM public.article_publication ap "
            "JOIN public.article a ON a.id = ap.article_id "
            "JOIN public.article_revision ar ON ar.article_id = ap.article_id AND ar.revision = ap.revision "
            "LEFT JOIN public.article_revision_category arc ON arc.article_id = ap.article_id AND arc.revision = ap.revision "
            "LEFT JOIN public.category cat ON cat.id = arc.category_id "
            "{} "
            "{} "
            "WHERE NOT a.deleted "
            "ORDER BY a.created_at DESC, a.id DESC",
            has_views_tbl ? "COALESCE(art.views, 0)::int4" : "0::int4",
            has_pub_cover ? "COALESCE(encode(apm.content_hash, 'hex'), '')" : "''::text",
            has_views_tbl ? "LEFT JOIN public.article_read_total art ON art.article_id = a.id" : "",
            has_pub_cover
                ? "LEFT JOIN public.article_publication_cover apc ON apc.article_id = ap.article_id AND apc.publication_id = ap.publication_id "
                  "LEFT JOIN public.article_publication_media apm ON apm.article_id = apc.article_id AND apm.publication_id = apc.publication_id AND apm.asset_id = apc.asset_id"
                : "");

        auto art_rows = db.query(art_sql);

        auto tag_rows = db.query(
            "SELECT ap.article_id, t.id, t.name, COALESCE(t.description, '') "
            "FROM public.article_publication ap "
            "JOIN public.article a ON a.id = ap.article_id "
            "JOIN public.article_revision_tag artg ON artg.article_id = ap.article_id AND artg.revision = ap.revision "
            "JOIN public.tag t ON t.id = artg.tag_id "
            "WHERE NOT a.deleted "
            "ORDER BY ap.article_id ASC, t.id ASC");

        std::unordered_map<std::int32_t, std::vector<contracts::TagItem>> tags_by_article;
        for (const auto& tr : tag_rows.rows) {
            tags_by_article[tr[0].as_i32()].push_back(contracts::TagItem{
                tr[1].as_i32(), tr[2].as_str(), tr[3].as_str()
            });
        }

        auto rights_rows = db.query(
            "SELECT apr.article_id, apr.id, arr.enabled, arr.license_type, arr.copyright_holder, "
            "       arr.copyright_year, arr.rights_statement, arr.attribution_template, arr.copy_policy, "
            "       arr.max_excerpt_chars, arr.allow_code_copy, arr.show_public_badge, arr.proof_binding_enabled "
            "FROM public.article_publication ap "
            "JOIN public.article_publication_rights apr ON apr.publication_id = ap.publication_id "
            "JOIN public.article_revision_rights arr ON arr.article_id = apr.article_id AND arr.revision = apr.revision");

        std::unordered_map<std::int32_t, contracts::ArticleRightsSummary> rights_by_article;
        for (const auto& rr : rights_rows.rows) {
            contracts::ArticleRightsSummary rs;
            rs.snapshot_id = rr[1].as_i64();
            rs.enabled = rr[2].as_bool();
            rs.license_type = rr[3].as_str();
            rs.copyright_holder = rr[4].as_str();
            rs.copyright_year = rr[5].as_i32();
            rs.rights_statement = rr[6].as_str();
            rs.attribution_template = rr[7].as_str();
            rs.copy_policy = rr[8].as_str();
            rs.max_excerpt_chars = rr[9].as_i32();
            rs.allow_code_copy = rr[10].as_bool();
            rs.show_public_badge = rr[11].as_bool();
            rs.proof_binding_enabled = rr[12].as_bool();
            rights_by_article[rr[0].as_i32()] = std::move(rs);
        }

        std::unordered_map<std::int32_t, std::int32_t> cat_counts;
        std::unordered_map<std::int32_t, std::int32_t> tag_counts_map;

        snap->articles.reserve(art_rows.row_count());
        for (const auto& ar : art_rows.rows) {
            contracts::PublishedArticleRecord rec;
            rec.id = ar[0].as_i32();
            rec.revision = ar[1].as_i64();
            rec.revision_no = static_cast<std::int32_t>(std::min<std::int64_t>(rec.revision, 2'000'000'000LL));
            rec.published_generation = ar[2].as_i64();
            rec.publication_no = ar[3].as_i32(1);
            rec.title = ar[4].as_str();
            rec.body_markdown = ar[5].as_str();
            rec.summary = ar[6].as_str();
            rec.created_at_ms = ar[7].as_unix_ms();
            rec.updated_at_ms = ar[8].as_unix_ms();
            rec.published_at_ms = ar[9].as_unix_ms();
            rec.category_id = ar[10].as_i32();
            rec.category_name = ar[11].as_str();
            rec.views = ar[12].as_i32();
            std::string cover_hex = ar[13].as_str();
            if (!cover_hex.empty()) {
                rec.cover_url = std::format("/public-media/{}/{}/{}", rec.id, rec.published_generation, cover_hex);
            }
            if (rec.summary.empty()) {
                auto ext = markdown::extract_for_search(rec.body_markdown);
                if (!ext.body_text.empty()) {
                    std::size_t cut = std::min<std::size_t>(240, ext.body_text.size());
                    while (cut > 0 && cut < ext.body_text.size() &&
                           (static_cast<std::uint8_t>(ext.body_text[cut]) & 0xC0u) == 0x80u) {
                        --cut;
                    }
                    rec.summary = ext.body_text.substr(0, cut);
                }
            }
            rec.body_html = markdown::render_safe_html(rec.body_markdown);
            if (auto tit = tags_by_article.find(rec.id); tit != tags_by_article.end()) {
                rec.tags = tit->second;
            }
            if (auto rit = rights_by_article.find(rec.id); rit != rights_by_article.end()) {
                rec.rights = rit->second;
            }
            if (rec.category_id > 0) ++cat_counts[rec.category_id];
            for (const auto& tg : rec.tags) ++tag_counts_map[tg.id];

            snap->article_index_by_id[rec.id] = snap->articles.size();
            snap->articles.push_back(std::move(rec));
        }

        auto all_cats = db.query("SELECT id, name, COALESCE(description, '') FROM public.category ORDER BY id ASC");
        for (const auto& cr : all_cats.rows) {
            std::int32_t cid = cr[0].as_i32();
            snap->categories.push_back(contracts::CategoryItem{
                cid, cr[1].as_str(), cr[2].as_str(), cat_counts[cid]
            });
        }

        auto all_tags = db.query("SELECT id, name, COALESCE(description, '') FROM public.tag ORDER BY id ASC");
        for (const auto& tr : all_tags.rows) {
            std::int32_t tid = tr[0].as_i32();
            snap->tags.push_back(contracts::TagItem{tid, tr[1].as_str(), tr[2].as_str()});
            snap->tag_counts.push_back(tag_counts_map[tid]);
        }

        tx.commit();
    }

    const std::string default_base = std::format("{}://{}", "http", "localhost");
    const std::string base = snap->seo.base_url.empty() ? default_base : snap->seo.base_url;

    for (const auto& a : snap->articles) {
        snap->preencoded_article_detail_aeds[a.id] = contracts::encode_article_detail_frame(snap->generation, a);
        std::string page_html = std::format(
            "<!DOCTYPE html><html lang=\"zh-CN\"><head><meta charset=\"utf-8\">"
            "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
            "<title>{} - {}</title>"
            "<meta name=\"description\" content=\"{}\">"
            "<link rel=\"canonical\" href=\"{}/articles/{}\">"
            "</head><body><main><article><h1>{}</h1><time datetime=\"{}\">{}</time>"
            "<div class=\"article-body\">{}</div></article></main></body></html>",
            xml_escape(a.title), xml_escape(snap->seo.title),
            xml_escape(a.summary), base, a.id,
            xml_escape(a.title), format_rfc3339(a.published_at_ms), format_rfc3339(a.published_at_ms),
            a.body_html);
        snap->preencoded_article_html[a.id] = str_to_bytes(page_html);
    }

    snap->preencoded_categories_aeds = contracts::encode_category_list_frame(snap->generation, snap->categories);
    snap->preencoded_tags_aeds = contracts::encode_tag_list_frame(snap->generation, snap->tags, snap->tag_counts);
    snap->preencoded_seo_aeds = contracts::encode_seo_config_frame(snap->seo);
    snap->preencoded_compliance_aeds = contracts::encode_compliance_config_frame(snap->compliance);

    {
        std::vector<contracts::PublishedArticleRecord> sorted_hot = snap->articles;
        std::sort(sorted_hot.begin(), sorted_hot.end(), [](const auto& x, const auto& y) {
            if (x.views != y.views) return x.views > y.views;
            return x.id > y.id;
        });
        if (sorted_hot.size() > 10) sorted_hot.resize(10);
        snap->preencoded_hot_top10_aeds = contracts::encode_article_hot_frame(snap->generation, sorted_hot);
    }

    static constexpr std::array<std::string_view, 5> kKnownSlugs = {"about", "friends", "links", "privacy", "terms"};
    for (auto slug : kKnownSlugs) {
        std::string s_slug(slug);
        if (auto it = db_pages.find(s_slug); it != db_pages.end()) {
            snap->preencoded_site_pages_aeds[s_slug] =
                contracts::encode_page_content_frame(slug, it->second.first, 0, it->second.second);
        } else if (!caps_.site_pages_dir.empty()) {
            try {
                auto dir = sys::DirFd::open_dir(caps_.site_pages_dir, false, false);
                auto f = dir.open_readonly_no_follow(s_slug + ".md");
                auto bytes = f.read_all(wire::limits::PageContentBytes);
                std::string_view md(reinterpret_cast<const char*>(bytes.data()), bytes.size());
                snap->preencoded_site_pages_aeds[s_slug] = contracts::encode_page_content_frame(slug, 1, 0, md);
            } catch (...) {}
        }
    }

    const std::size_t feed_limit = std::min<std::size_t>(20, snap->articles.size());
    const std::int64_t latest_ms = snap->articles.empty() ? unix_ms_now() : snap->articles[0].published_at_ms;

    {
        std::string rss = std::format(
            "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
            "<rss version=\"2.0\"><channel><title>{}</title><link>{}</link>"
            "<description>{}</description><lastBuildDate>{}</lastBuildDate>",
            xml_escape(snap->seo.title), xml_escape(base),
            xml_escape(snap->seo.description), format_rfc2822(latest_ms));
        for (std::size_t i = 0; i < feed_limit; ++i) {
            const auto& a = snap->articles[i];
            rss += std::format(
                "<item><title>{}</title><link>{}/articles/{}</link>"
                "<guid isPermaLink=\"true\">{}/articles/{}</guid>"
                "<pubDate>{}</pubDate><description>{}</description></item>",
                xml_escape(a.title), xml_escape(base), a.id,
                xml_escape(base), a.id, format_rfc2822(a.published_at_ms), xml_escape(a.summary));
        }
        rss += "</channel></rss>\n";
        snap->preencoded_rss_xml = str_to_bytes(rss);
    }

    {
        const std::string atom_ns = std::format("{}://{}", "http", "www.w3.org/2005/Atom");
        std::string atom = std::format(
            "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
            "<feed xmlns=\"{}\"><title>{}</title>"
            "<id>{}/</id><link href=\"{}/\"/><updated>{}</updated>",
            atom_ns, xml_escape(snap->seo.title), xml_escape(base), xml_escape(base), format_rfc3339(latest_ms));
        for (std::size_t i = 0; i < feed_limit; ++i) {
            const auto& a = snap->articles[i];
            atom += std::format(
                "<entry><title>{}</title><id>{}/articles/{}</id>"
                "<link href=\"{}/articles/{}\"/><updated>{}</updated>"
                "<summary>{}</summary></entry>",
                xml_escape(a.title), xml_escape(base), a.id,
                xml_escape(base), a.id, format_rfc3339(a.updated_at_ms), xml_escape(a.summary));
        }
        atom += "</feed>\n";
        snap->preencoded_atom_xml = str_to_bytes(atom);
    }

    {
        json::Array items;
        for (std::size_t i = 0; i < feed_limit; ++i) {
            const auto& a = snap->articles[i];
            json::Object entry;
            entry.emplace_back("id", std::format("{}/articles/{}", base, a.id));
            entry.emplace_back("url", std::format("{}/articles/{}", base, a.id));
            entry.emplace_back("title", a.title);
            entry.emplace_back("summary", a.summary);
            entry.emplace_back("content_html", a.body_html);
            entry.emplace_back("date_published", format_rfc3339(a.published_at_ms));
            items.emplace_back(std::move(entry));
        }
        json::Object feed;
        feed.emplace_back("version", std::format("{}://{}", "https", "jsonfeed.org/version/1.1"));
        feed.emplace_back("title", snap->seo.title);
        feed.emplace_back("home_page_url", base + "/");
        feed.emplace_back("feed_url", base + "/feed.json");
        feed.emplace_back("description", snap->seo.description);
        feed.emplace_back("items", std::move(items));
        snap->preencoded_feed_json = str_to_bytes(json::stringify(json::Value(std::move(feed))));
    }

    {
        const std::string sm_ns = std::format("{}://{}", "http", "www.sitemaps.org/schemas/sitemap/0.9");
        std::string sm = std::format(
            "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
            "<urlset xmlns=\"{}\">", sm_ns);
        sm += std::format("<url><loc>{}/</loc></url>", xml_escape(base));
        for (const auto& a : snap->articles) {
            sm += std::format("<url><loc>{}/articles/{}</loc><lastmod>{}</lastmod></url>",
                              xml_escape(base), a.id, format_rfc3339(a.updated_at_ms));
        }
        sm += "</urlset>\n";
        snap->preencoded_sitemap_xml = str_to_bytes(sm);
    }

    snap->preencoded_robots_txt = str_to_bytes(std::format(
        "User-agent: *\nAllow: /\nDisallow: /api/\nSitemap: {}/sitemap.xml\n", base));

    {
        json::Object mf;
        mf.emplace_back("name", snap->seo.manifest_name);
        mf.emplace_back("short_name", snap->seo.manifest_short_name);
        mf.emplace_back("start_url", "/");
        mf.emplace_back("display", "standalone");
        mf.emplace_back("theme_color", snap->seo.theme_color);
        mf.emplace_back("background_color", snap->seo.background_color);
        snap->preencoded_manifest_json = str_to_bytes(json::stringify(json::Value(std::move(mf))));
    }

    snap->preencoded_index_shell_html = str_to_bytes(std::format(
        "<!DOCTYPE html><html lang=\"zh-CN\"><head><meta charset=\"utf-8\">"
        "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
        "<title>{}</title><meta name=\"description\" content=\"{}\">"
        "<link rel=\"manifest\" href=\"/manifest.webmanifest\">"
        "<link rel=\"alternate\" type=\"application/rss+xml\" href=\"/rss.xml\">"
        "<link rel=\"alternate\" type=\"application/atom+xml\" href=\"/atom.xml\">"
        "</head><body><div id=\"app\"><h1>{}</h1></div></body></html>",
        xml_escape(snap->seo.title), xml_escape(snap->seo.description), xml_escape(snap->seo.title)));

    snap->search_engine.build(snap->generation, snap->articles, caps_.local_search_corpus, caps_.wide_search_corpus);

    lease_.require_current();
    store_snapshot(snap);
    return snap;
}

void InboxStreamHub::register_reader_socket(Uuid user_uuid, std::shared_ptr<http::WebSocketConnection> ws) {
    std::lock_guard lk(mu_);
    reader_sockets_[user_uuid].push_back(std::move(ws));
}

void InboxStreamHub::unregister_reader_socket(Uuid user_uuid, const std::shared_ptr<http::WebSocketConnection>& ws) {
    std::lock_guard lk(mu_);
    auto it = reader_sockets_.find(user_uuid);
    if (it == reader_sockets_.end()) return;
    std::erase_if(it->second, [&](const std::weak_ptr<http::WebSocketConnection>& w) {
        auto sp = w.lock();
        return !sp || sp == ws;
    });
    if (it->second.empty()) reader_sockets_.erase(it);
}

void InboxStreamHub::notify_reader(Uuid user_uuid, std::span<const std::uint8_t> wake_frame) {
    std::vector<std::shared_ptr<http::WebSocketConnection>> targets;
    {
        std::lock_guard lk(mu_);
        auto it = reader_sockets_.find(user_uuid);
        if (it == reader_sockets_.end()) return;
        for (auto wit = it->second.begin(); wit != it->second.end();) {
            if (auto sp = wit->lock(); sp && sp->is_open()) {
                targets.push_back(std::move(sp));
                ++wit;
            } else {
                wit = it->second.erase(wit);
            }
        }
    }
    for (const auto& t : targets) (void)t->send_binary(wake_frame);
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
    std::vector<std::shared_ptr<http::WebSocketConnection>> targets;
    {
        std::lock_guard lk(mu_);
        for (auto wit = admin_sockets_.begin(); wit != admin_sockets_.end();) {
            if (auto sp = wit->lock(); sp && sp->is_open()) {
                targets.push_back(std::move(sp));
                ++wit;
            } else {
                wit = admin_sockets_.erase(wit);
            }
        }
    }
    for (const auto& t : targets) (void)t->send_binary(wake_frame);
}

std::optional<AuthenticatedActor> ServerRuntimeContext::optional_reader(
    pg::PgConnection& db,
    const http::Request& req) const {
    auto tok = req.cookie(SiteCapabilities::reader_cookie_name());
    if (!tok || tok->empty() || tok->size() > 256) return std::nullopt;

    std::array<std::uint8_t, 32> digest{};
    if (auto hex_bytes = from_hex(*tok, true); hex_bytes && hex_bytes->size() == 32) {
        digest = crypto::Sha256::hash(*hex_bytes);
    } else if (auto b64_bytes = base64url_decode(*tok); b64_bytes && b64_bytes->size() == 32) {
        digest = crypto::Sha256::hash(*b64_bytes);
    } else {
        digest = crypto::Sha256::hash(*tok);
    }

    std::array<pg::PgParam, 1> p = {pg::PgParam::bytea(digest)};
    auto rows = db.query(
        "SELECT u.id, u.name, u.generation, s.expires_at, COALESCE(ps.account_id, 0), s.totp_verified_at "
        "FROM public.user_session s "
        "JOIN public.blog_user u ON u.id = s.user_id "
        "LEFT JOIN public.passkey_subject ps ON ps.user_id = u.id "
        "WHERE s.digest = $1 AND u.enabled AND s.generation = u.generation "
        "  AND s.expires_at > pg_catalog.clock_timestamp()",
        p);
    if (rows.empty()) return std::nullopt;

    AuthenticatedActor actor;
    actor.uuid = rows[0][0].as_uuid();
    actor.handle_or_name = rows[0][1].as_str();
    actor.generation = rows[0][2].as_i64();
    actor.expires_at_ms = rows[0][3].as_unix_ms();
    actor.account_id = rows[0][4].as_i32();
    if (!rows[0][5].is_null) actor.totp_verified_at_ms = rows[0][5].as_unix_ms();
    actor.is_admin = false;
    actor.token_sha256 = digest;
    actor.session_id_hex = to_lower_hex(digest);
    return actor;
}

AuthenticatedActor ServerRuntimeContext::require_reader(
    pg::PgConnection& db,
    const http::Request& req) const {
    if (auto a = optional_reader(db, req)) return *a;
    throw BusinessError(Rejection::Unauthorized, "Authentication required.");
}

AuthenticatedActor ServerRuntimeContext::require_admin(
    pg::PgConnection& db,
    const http::Request& req,
    bool require_permission_header) const {
    if (!capabilities.admin_enabled) {
        throw BusinessError(Rejection::NotFound, "Not found.");
    }
    if (require_permission_header) {
        auto perm = req.header(wire::headers::AdminPermissionSession);
        if (!perm || *perm != "1") {
            throw BusinessError(Rejection::Forbidden, "Missing administrator permission session header.");
        }
    }

    std::string cookie_name = capabilities.author_cookie_name();
    auto tok = req.cookie(cookie_name);
    if (!tok || tok->empty() || tok->size() > 256) {
        throw BusinessError(Rejection::Unauthorized, "Administrator authentication required.");
    }

    std::array<std::uint8_t, 32> digest{};
    if (auto hex_bytes = from_hex(*tok, true); hex_bytes && hex_bytes->size() == 32) {
        digest = crypto::Sha256::hash(*hex_bytes);
    } else if (auto b64_bytes = base64url_decode(*tok); b64_bytes && b64_bytes->size() == 32) {
        digest = crypto::Sha256::hash(*b64_bytes);
    } else {
        digest = crypto::Sha256::hash(*tok);
    }

    std::array<pg::PgParam, 1> p = {pg::PgParam::bytea(digest)};
    auto rows = db.query(
        "SELECT ap.id, ap.handle, ap.generation, s.expires_at "
        "FROM public.admin_session s "
        "JOIN public.admin_principal ap ON ap.id = s.principal_id "
        "WHERE s.digest = $1 AND ap.enabled AND s.generation = ap.generation "
        "  AND s.expires_at > pg_catalog.clock_timestamp()",
        p);
    if (rows.empty()) {
        throw BusinessError(Rejection::Unauthorized, "Administrator session invalid or expired.");
    }

    AuthenticatedActor actor;
    actor.uuid = rows[0][0].as_uuid();
    actor.account_id = 1;
    actor.handle_or_name = rows[0][1].as_str();
    actor.generation = rows[0][2].as_i64();
    actor.expires_at_ms = rows[0][3].as_unix_ms();
    actor.is_admin = true;
    actor.token_sha256 = digest;
    actor.session_id_hex = to_lower_hex(digest);
    return actor;
}

} // namespace fsus::server
