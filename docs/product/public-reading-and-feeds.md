# Public Reading, Feeds, Read-Proof, and Traffic Analytics

> **Role**: Functional contract
> **Audience**: Frontend/backend engineers and site operators
> **Authority**: Implemented in `src/http_public/public_and_media_endpoints.cpp`, `src/http_public/capabilities_and_snapshot.cpp`, `src/server_domains/admin_governance_endpoints.cpp`, `contracts/site-locales.json`, and `contracts/public-navigation.json`.

## 1. Scope & Boundaries

Covers all unauthenticated public reading surfaces served from the lock-free immutable `PublicSnapshot` (zero database hits on hot paths) plus verified read-count proofs and privacy-preserving 30-day traffic statistics:

- Home/archive/taxonomy article lists, single-article AEDS + SSR HTML shells, related reading, and 30 s hot-article rankings.
- Site capabilities (`<meta name="fsus-*">`), runtime SEO/compliance configuration overrides, static/DB-edited site pages (`/about`, `/privacy`, `/guidelines`, `/copyright`), locales (`zh-CN` / `en`), and navigation snapshots.
- Feeds (RSS 2.0, Atom, JSON Feed), paginated Sitemaps (`45,000` URLs/page), `robots.txt`, and `manifest.webmanifest`.
- Dwell-verified article read-proofs (`8000 ms`) and cookieless 30-day traffic analytics.
- **Explicit non-goals**: Does not track individual visitors via cookies, client fingerprints, or raw IP storage.

## 2. Prerequisites & Configuration

| Variable / Resource | Default | Effect |
| --- | --- | --- |
| `FSUSBLOG_PUBLIC_ORIGIN` | unset | Sets canonical SEO `base_url`, Feed links, Sitemap URLs, and origin enforcement |
| `FSUSBLOG_SEO_TITLE` / `FSUSBLOG_SEO_DESCRIPTION` / `FSUSBLOG_SEO_AUTHOR` | `"FsusBlog"` / `""` / `""` | Baseline SEO values overridden at runtime by `public.site_config_override` |
| `FSUSBLOG_SITE_PAGES` / `FSUSBLOG_SITE_PAGES_DIR` | `""` | Static Markdown fallback directory for `/about`, `/privacy`, `/guidelines`, `/copyright` |
| `FSUSBLOG_PUBLIC_HOT_ARTICLES` | `1` | Enables `/api/binary/article/hot/{size}.aeds` and 30 s background ranking refresh |
| `FSUSBLOG_ARTICLE_READ_PROOF` | `1` | Enables `/api/v2/public/articles/{id}/{pub}/read/{challenge,submit}.aeds` |
| `FSUSBLOG_SITE_TRAFFIC` / `FSUSBLOG_SITE_TRAFFIC_COLLECT` | `1` / `0` | Controls traffic display, 10 s flush to `site_traffic_daily`, and 29-day pruning |
| `FSUSBLOG_SITE_TRAFFIC_REGIONS` | `""` | CSV (`cidr,code`) IPv4 CIDR region lookup table (max `512` regions) |

## 3. Behavior Contract

### 3.1 Public Lists, Detail, Taxonomy & Related Reading

- **Lists**: `GET /api/binary/article/list/{home,archive,category/{id},tag/{id}}/{page:int}/{size:int}.aeds` accepts `page` `1..10000`, `size` `1..100`, `sort=latest|popular|oldest`, `keyword<=256 B`, and optional HMAC-SHA256-signed `ListCursor` bound to the active snapshot generation. Home10, Home20, and Archive10 serve pre-encoded, precompressed buffers directly on the reactor thread; emits `X-Fsus-Search-Index-Generation`.
- **Detail & SSR**: `GET /api/binary/article/{id}.aeds` and `GET /article/{id:int}` (`/articles/{id:int}`) serve Tier-1 prewarmed articles (`1,200` newest) inline on the reactor, falling back to the 16-shard `ColdArticleCache` on `cold_work` with SingleFlight deduplication. Emits `X-Fsus-Public-Article-Media: 1` when published media attachments exist.
- **Related Reading**: `GET /api/binary/article/{articleId:int}/related.aeds` (`?publication=`) scores up to `121` candidates per shared taxonomy (`+10` same category, `+15` per shared tag), returns up to `6` items, and caches in a 256-entry per-snapshot LRU. The reader requests `?publication=<id>&neighbors=1` for the previous and next articles in creation order. This mode requires the current publication ID and emits an `ArticleRelatedReading` frame with zero recommendations and absent summaries.
- **Hot Articles**: `GET|HEAD /api/binary/article/hot/{size}.aeds` (`size` `1..100`, `?generation=`) serves from `HotArticlesProjection` with SHA-256 ETags and `304` support (`HEAD` returns `204` and requires `generation`). Refreshed every `30 s` without overwriting newer snapshot generations.
- **Taxonomy**: `GET /api/binary/category`, `GET /api/binary/tag`, `GET /api/binary/category/{id:int}.aeds`, `GET /api/binary/tag/{id:int}.aeds`, `GET /api/binary/tag/by-name.aeds?name=`.

### 3.2 Site Configuration, Pages, Locales & Distribution

- **Runtime Site Config**: `GET /api/binary/system/seo` and `GET /api/binary/system/compliance` reflect `site_config_override` merged over environment defaults. Admin updates require Scoped PoW (`admin-site-config:<uuid>`) and `UpdateSiteConfig` Passkey Step-Up (`POST /api/v2/admin/identity/site-config/save.aeds`).
- **Site Pages**: `GET /api/binary/system/page/{slug}` and SSR `GET|HEAD /about`, `/privacy`, `/guidelines`, `/copyright` read from `site_page_content` (falling back to `FSUSBLOG_SITE_PAGES`). Unconfigured pages emit `X-Robots-Tag: noindex, follow`. Admin online edits require Scoped PoW (`admin-site-page:<uuid>`) and `PublishSitePage` Passkey Step-Up (`/api/v2/admin/identity/site-pages/publish.aeds`; legacy alias `PUT /api/binary/system/page`).
- **Locales & Navigation**: `contracts/site-locales.json` (`zh-CN`, `en`) and `contracts/public-navigation.json` (`/`, `/archive`, `/about`) are embedded in `fsus.resources`; `GET|PUT /api/binary/locale-preference` manages cookie `fsus_locale`; `GET /api/public/navigation-snapshot.aeds` returns live navigation and pinned articles.
- **Feeds & Sitemaps (`GET|HEAD`)**:
  - Top 50 published articles: `/feed/rss.xml` (`/api/Article/rss`, `/rss.xml`), `/feed/atom.xml` (`/atom.xml`), `/feed/feed.json` (`/feed.json`).
  - Sitemaps: `/sitemap.xml` and `/sitemap/{page:int}.xml` (`45,000` URLs/page; automatically emits `<sitemapindex>` when exceeding 1 page), plus `/robots.txt` and `/manifest.webmanifest`.

### 3.3 Article Read-Proof & Privacy-Preserving Traffic Analytics

- **Verified Read-Proof**:
  1. `POST /api/v2/public/articles/{id:int}/{publication:long}/read/challenge.aeds` issues a 56-byte HMAC-SHA256 ticket (`ArticleReadDwellMs = 8000 ms`).
  2. `POST .../read/submit.aeds` enforces dwell `7500 ms .. 3600 s`, maps dwell to buckets (`<20s=0`, `20-60s=1`, `60-180s=2`, `>=180s=3`), checks a wait-free 65,536-slot 4-way deduplication filter, and atomically records into `scoped_pow_consumed` (2 h TTL), `article_read_total`, `article_read_hour`, and `article_read_dwell`, returning a 1-byte receipt (`0|1`).
- **30-Day Site Traffic**: `server_main.cpp` observes HTTP `200` `GET`/`HEAD` public HTML routes inside a lock-free 16-stripe `SiteTrafficAggregator`, flushes every `10 s` to `site_traffic_daily`, and prunes rows older than `29` days every `30 s`. Admin reads 30-day totals and top-30 regions via `GET /api/v2/admin/identity/site-traffic.aeds`.

## 4. Security & Privacy Boundaries

- Retracted or deleted articles vanish immediately upon `PublicSnapshot` swap; stale publication IDs fail closed with `404`.
- Public HTML shells enforce strict CSP, `X-Frame-Options: DENY`, `X-Content-Type-Options: nosniff`, `Referrer-Policy: same-origin`, and HSTS on HTTPS.
- Traffic analytics stores only daily aggregates and optional coarse CIDR region codes—never raw IP addresses or session identifiers.

## 5. Verification Entry Points

- `python3 tools/test.py native --filter 'markdown.*' --filter 'cache.*'` (`markdown.article_timestamp_rendering`, `markdown.article_shell_splice`, `cache.filtered_list_frame`, `cache.tiered_and_projections`)
- `python3 tools/test.py e2e --filter test_02_public_content` (covers home/archive/detail/RSS/Atom/JSON Feed/Sitemap, read-proof dwell, hot articles, site pages, site config overrides, and traffic aggregation)
