# Public Reading, Feeds, Read-Proof, and Traffic Analytics

> **Role**: Functional contract
> **Audience**: Frontend/backend engineers and site operators
> **Authority**: Implemented in `src/http_public/public_and_media_endpoints.cpp`, `src/http_public/capabilities_and_snapshot.cpp`, `src/server_domains/admin_governance_endpoints.cpp`, `contracts/site-locales.json`, and `contracts/public-navigation.json`.

## 1. Scope & Boundaries

Covers all unauthenticated public reading surfaces served from the lock-free immutable `PublicSnapshot` (zero database hits on hot paths) plus verified read-count proofs and privacy-preserving 30-day traffic statistics:

- Home/archive/taxonomy article lists, single-article AEDS + SSR HTML shells, related reading, and 30 s hot-article rankings.
- Site capabilities (`<meta name="fsus-*">`), runtime SEO/compliance configuration overrides, static/DB-edited site pages (`/about`, `/privacy`, `/guidelines`, `/copyright`), locales (`zh-CN` / `en`), and navigation snapshots.
- Feeds (RSS 2.0, Atom, JSON Feed), paginated Sitemaps (`45,000` URLs/page), `robots.txt`, and `manifest.webmanifest`.
- Dwell-verified article read-proofs (`8000 ms`) and cookieless multi-dimensional traffic analytics (`24h`/`7d`/`30d`/`90d`, daily memory-only salt HyperLogLog UV, regions, paths, referrers, clients, and crawler/feed separation).
- **Explicit non-goals**: Does not track individual visitors via cookies, client fingerprints, or raw IP storage.

## 2. Prerequisites & Configuration

| Variable / Resource | Default | Effect |
| --- | --- | --- |
| `FSUSBLOG_PUBLIC_ORIGIN` | unset | Sets canonical SEO `base_url`, Feed links, Sitemap URLs, and origin enforcement |
| `FSUSBLOG_SEO_TITLE` / `FSUSBLOG_SEO_DESCRIPTION` / `FSUSBLOG_SEO_AUTHOR` | `"FsusBlog"` / `""` / `""` | Baseline SEO values overridden at runtime by `public.site_config_override` |
| `FSUSBLOG_SITE_PAGES` / `FSUSBLOG_SITE_PAGES_DIR` | `""` | Static Markdown fallback directory for `/about`, `/privacy`, `/guidelines`, `/copyright` |
| `FSUSBLOG_PUBLIC_HOT_ARTICLES` | `1` | Enables `/api/binary/article/hot/{size}.aeds` and 30 s background ranking refresh |
| `FSUSBLOG_ARTICLE_READ_PROOF` | `1` | Enables `/api/v2/public/articles/{id}/{pub}/read/{challenge,submit}.aeds` |
| `FSUSBLOG_SITE_TRAFFIC` / `FSUSBLOG_SITE_TRAFFIC_COLLECT` | `1` / `0` | Controls traffic display, 10 s batch flush to traffic rollup tables, configurable pruning, and admin analytics endpoints |
| `FSUSBLOG_SITE_TRAFFIC_RETENTION_DAYS` / `FSUSBLOG_SITE_TRAFFIC_HOURLY_RETENTION_DAYS` | `180` / `14` | Daily (`30..3650`) and hourly (`2..90`) traffic retention windows |
| `FSUSBLOG_SITE_TRAFFIC_REGIONS` | `""` | CSV (`cidr,code`) IPv4 + IPv6 CIDR region lookup table (max `512` regions) |

## 3. Behavior Contract

### 3.1 Public Lists, Detail, Taxonomy & Related Reading

- **Lists**: `GET /api/binary/article/list/{home,archive,category/{id},tag/{id}}/{page:int}/{size:int}.aeds` accepts `page` `1..10000`, `size` `1..100`, `sort=latest|popular|oldest`, `keyword<=256 B`, and optional HMAC-SHA256-signed `ListCursor` bound to the active snapshot generation. Home10, Home20, Archive10, and Archive20 serve pre-encoded, precompressed buffers directly on the reactor thread. Later size-10 latest home and archive pages, including cursor pages whose offset is a multiple of 10, borrow the matching snapshot page the same way. Later size-20 latest home and archive pages, including cursor pages whose offset is a multiple of 20, use the same snapshot borrow. Size-10 latest category and tag pages use the same snapshot borrow. Unchanged size-10 and size-20 pages are reused across generations when the list article fields match and a page that still carries a next cursor also keeps the same generation. Emits `X-Fsus-Search-Index-Generation`. A reactor hit on a cached filtered list page borrows the frame through the list-cache RCU pin. A reactor admission of a newly encoded filtered page uses the same borrow after the cache insert.
- **Detail & SSR**: `GET /api/binary/article/{id}.aeds` and `GET /article/{id:int}` (`/articles/{id:int}`) serve Tier-1 prewarmed articles (`1,200` newest) inline on the reactor, falling back to the 64-shard `ColdArticleCache`. A reactor hit borrows the cached artifact through the shard RCU pin; misses offload to `cold_work` with SingleFlight deduplication. Emits `X-Fsus-Public-Article-Media: 1` when published media attachments exist.
- **Related Reading**: `GET /api/binary/article/{articleId:int}/related.aeds` (`?publication=`) scores up to `121` candidates per shared taxonomy (`+10` same category, `+15` per shared tag), returns up to `6` items, and caches in a 256-entry per-snapshot LRU. A reactor hit borrows the cached frame through the LRU RCU pin. The reader requests `?publication=<id>&neighbors=1` for the previous and next articles in creation order. This mode requires the current publication ID and emits an `ArticleRelatedReading` frame with zero recommendations and absent summaries. Snapshot assembly preencodes immutable neighbor frames so the reactor borrows them without per-request encoding. The entire projection is shared across generations only if the ordered visible article IDs, creation timestamps and titles match exactly. A change rebuilds the projection; the current snapshot and publication guards remain authoritative. The chronological reason is a named `string_view` that outlives neighbor encoding.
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
  2. `POST .../read/submit.aeds` enforces dwell `7500 ms .. 3600 s`, excludes active administrator sessions (`is_active_admin_request`) and automated bots/crawlers (`classify_user_agent(...).is_bot`, returning `0` without writing to the database) so verified reads stay aligned with human-only traffic analytics, maps dwell to buckets (`<20s=0`, `20-60s=1`, `60-180s=2`, `>=180s=3`), checks a wait-free 65,536-slot 4-way deduplication filter, and atomically records into `scoped_pow_consumed` (2 h TTL), `article_read_total`, `article_read_hour`, and `article_read_dwell`, returning a 1-byte receipt (`0|1`).
- **Cookieless Multi-Dimensional Site Traffic & Analytics**:
  - `server_main.cpp` observes HTTP `200` `GET`/`HEAD` canonical public HTML pages and `/feed/*` subscriptions inside the 16-shard `SiteTrafficAggregator`, automatically excluding active administrator sessions via a wait-free RCU digest cache (`AdminSessionDigestTracker`). The same thread reuses the last SHA-384 session-cookie digest when the cookie bytes are unchanged, including later reader and administrator cache lookups on that thread, and wipes the cached token when the bytes change. Refresh-token cookies still hash independently. The same thread also reuses the last User-Agent classification and Referer classification when those header bytes are unchanged.
  - In-app Vue Router public route transitions (installed synchronously prior to app mount, excluding failed/cancelled navigations, initial SSR loads, and active admin sessions) send a cookieless `POST /api/v2/public/traffic/pageview.aeds` (`204`) frame to capture SPA page views without double-counting external referrers or pulling admin bundles into public landing chunks.
  - Unique visitors (UV) use a daily memory-only rotating 32-byte salt (`SHA-256`) folded into a fixed 4096-byte HyperLogLog sketch (`p = 12`), merged losslessly into `site_traffic_daily_summary` and `site_traffic_hourly` every `10 s` alongside `site_traffic_daily` (IPv4 + IPv6 CIDR regions), `site_traffic_article_region_daily` (per-article regional breakdown), `site_traffic_path_daily`, `site_traffic_referrer_daily` (host-only domains, path/query stripped), and `site_traffic_client_daily` (devices, browsers, crawlers, and feed readers).
  - Background worker prunes expired rows every `30 s` per `FSUSBLOG_SITE_TRAFFIC_RETENTION_DAYS` (`180` d) and `FSUSBLOG_SITE_TRAFFIC_HOURLY_RETENTION_DAYS` (`14` d).
  - Admin reads full multi-window analytics (`24h`/`7d`/`30d`/`90d`, human-only or including bots) via `GET /api/v2/admin/identity/site-traffic.aeds` and single-article read depth + verbatim regional breakdown drill-downs via `GET /api/v2/admin/identity/site-traffic/article/{id:int}.aeds` (rendered at `/admin/analytics`, with a compact 30-day summary at `/admin/site`).

## 4. Security & Privacy Boundaries

- Retracted or deleted articles vanish immediately upon `PublicSnapshot` swap; stale publication IDs fail closed with `404`.
- Public HTML shells enforce strict CSP, `X-Frame-Options: DENY`, `X-Content-Type-Options: nosniff`, `Referrer-Policy: same-origin`, and HSTS on HTTPS.
- Traffic analytics stores only aggregated counts, coarse IPv4/IPv6 CIDR region codes, host-only referrer domains, and lossy daily-salted 4096-byte HyperLogLog sketches—never raw IP addresses, tracking cookies, client fingerprints, or session identifiers. Active administrator sessions are excluded automatically.

## 5. Verification Entry Points

- `python3 tools/test.py native --filter 'markdown.*' --filter 'cache.*'` (`markdown.article_timestamp_rendering`, `markdown.article_shell_splice`, `cache.filtered_list_frame`, `cache.tiered_and_projections`)
- `python3 tools/test.py e2e --filter test_02_public_content` (covers home/archive/detail/RSS/Atom/JSON Feed/Sitemap, read-proof dwell, hot articles, site pages, site config overrides, and traffic aggregation)
