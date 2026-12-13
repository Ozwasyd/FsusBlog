-- FsusBlog V2 Operations Schema: appearance activation, site page editor, site config override, article reads, and site traffic.

CREATE TABLE public.appearance_activation (
    singleton boolean PRIMARY KEY CHECK (singleton),
    revision bigint NOT NULL CHECK (revision >= 0),
    theme_digest text NOT NULL CHECK (theme_digest = '' OR theme_digest ~ '^[0-9a-f]{96}$'),
    font_digest text NOT NULL CHECK (font_digest = '' OR font_digest ~ '^[0-9a-f]{96}$')
);
INSERT INTO public.appearance_activation VALUES (true, 0, '', '');

CREATE TABLE public.appearance_activation_audit (
    revision bigint PRIMARY KEY CHECK (revision > 0),
    principal_id uuid NOT NULL REFERENCES public.blog_user (id),
    rollback boolean NOT NULL,
    previous_theme_digest text NOT NULL,
    previous_font_digest text NOT NULL,
    theme_digest text NOT NULL,
    font_digest text NOT NULL,
    happened_at timestamptz NOT NULL
);

CREATE TABLE public.admin_appearance_step_up (
    digest bytea PRIMARY KEY CHECK (octet_length(digest) = 48),
    principal_id uuid NOT NULL REFERENCES public.blog_user (id),
    session_digest bytea NOT NULL REFERENCES public.user_session (digest) ON DELETE CASCADE
        CHECK (octet_length(session_digest) = 48),
    generation bigint NOT NULL CHECK (generation > 0),
    action integer NOT NULL CHECK (action = 4),
    body_digest bytea NOT NULL CHECK (octet_length(body_digest) = 48),
    options text CHECK (octet_length(options) BETWEEN 1 AND 8192),
    expires_at timestamptz NOT NULL,
    kind smallint NOT NULL,
    UNIQUE (session_digest, kind),
    CHECK ((kind = 1 AND options IS NOT NULL) OR (kind = 2 AND options IS NULL))
);

CREATE TABLE public.site_page_content (
    slug text PRIMARY KEY CHECK (slug = 'about' OR slug = 'privacy' OR slug = 'guidelines' OR slug = 'copyright'),
    revision bigint NOT NULL,
    markdown text CHECK (octet_length(markdown) <= 600000),
    CHECK ((revision = 0 AND markdown IS NULL) OR (revision > 0 AND markdown IS NOT NULL))
);
INSERT INTO public.site_page_content (slug, revision)
VALUES ('about', 0), ('privacy', 0), ('guidelines', 0), ('copyright', 0);

CREATE TABLE public.site_page_publish_audit (
    slug text NOT NULL REFERENCES public.site_page_content (slug),
    revision bigint NOT NULL CHECK (revision > 0),
    principal_id uuid NOT NULL REFERENCES public.blog_user (id),
    previous_digest bytea NOT NULL CHECK (octet_length(previous_digest) = 48),
    next_digest bytea NOT NULL CHECK (octet_length(next_digest) = 48),
    happened_at timestamptz NOT NULL,
    PRIMARY KEY (slug, revision)
);

CREATE TABLE public.admin_site_page_step_up (
    digest bytea PRIMARY KEY CHECK (octet_length(digest) = 48),
    principal_id uuid NOT NULL REFERENCES public.blog_user (id),
    session_digest bytea NOT NULL REFERENCES public.user_session (digest) ON DELETE CASCADE
        CHECK (octet_length(session_digest) = 48),
    generation bigint NOT NULL CHECK (generation > 0),
    action integer NOT NULL CHECK (action = 2),
    body_digest bytea NOT NULL CHECK (octet_length(body_digest) = 48),
    options text CHECK (octet_length(options) BETWEEN 1 AND 8192),
    expires_at timestamptz NOT NULL,
    kind smallint NOT NULL,
    UNIQUE (session_digest, kind),
    CHECK ((kind = 1 AND options IS NOT NULL) OR (kind = 2 AND options IS NULL))
);

CREATE TABLE public.site_config_override (
    singleton boolean PRIMARY KEY CHECK (singleton),
    revision bigint NOT NULL CHECK (revision >= 0),
    seo_json text CHECK (octet_length(seo_json) <= 16384),
    compliance_json text CHECK (octet_length(compliance_json) <= 16384),
    CHECK ((revision = 0 AND seo_json IS NULL AND compliance_json IS NULL) OR (revision > 0 AND seo_json IS NOT NULL AND compliance_json IS NOT NULL))
);
INSERT INTO public.site_config_override (singleton, revision) VALUES (true, 0);

CREATE TABLE public.site_config_audit (
    revision bigint PRIMARY KEY CHECK (revision > 0),
    principal_id uuid NOT NULL REFERENCES public.blog_user (id),
    previous_digest bytea NOT NULL CHECK (octet_length(previous_digest) = 48),
    next_digest bytea NOT NULL CHECK (octet_length(next_digest) = 48),
    happened_at timestamptz NOT NULL
);

CREATE TABLE public.admin_site_config_step_up (
    digest bytea PRIMARY KEY CHECK (octet_length(digest) = 48),
    principal_id uuid NOT NULL REFERENCES public.blog_user (id),
    session_digest bytea NOT NULL REFERENCES public.user_session (digest) ON DELETE CASCADE
        CHECK (octet_length(session_digest) = 48),
    generation bigint NOT NULL CHECK (generation > 0),
    action integer NOT NULL CHECK (action = 13),
    body_digest bytea NOT NULL CHECK (octet_length(body_digest) = 48),
    options text CHECK (octet_length(options) BETWEEN 1 AND 8192),
    expires_at timestamptz NOT NULL,
    kind smallint NOT NULL,
    UNIQUE (session_digest, kind),
    CHECK ((kind = 1 AND options IS NOT NULL) OR (kind = 2 AND options IS NULL))
);

CREATE TABLE public.article_read_hour (
    article_id integer NOT NULL REFERENCES public.article (id) CHECK (article_id > 0),
    hour_utc timestamptz NOT NULL CHECK (isfinite(hour_utc)) CHECK (hour_utc = date_trunc('hour', hour_utc, 'UTC')),
    count bigint NOT NULL CHECK (count > 0),
    PRIMARY KEY (article_id, hour_utc)
) WITH (fillfactor = 80);

CREATE TABLE public.article_read_dwell (
    article_id integer NOT NULL REFERENCES public.article (id) CHECK (article_id > 0),
    day_utc date NOT NULL CHECK (isfinite(day_utc)),
    bucket integer NOT NULL CHECK (bucket BETWEEN 0 AND 3),
    count bigint NOT NULL CHECK (count > 0),
    PRIMARY KEY (article_id, day_utc, bucket)
) WITH (fillfactor = 80);

CREATE TABLE public.article_read_epoch (
    singleton boolean PRIMARY KEY CHECK (singleton),
    last_epoch bigint CHECK (last_epoch >= 0)
);
INSERT INTO public.article_read_epoch (singleton) VALUES (true);

CREATE TABLE public.article_read_total (
    article_id integer PRIMARY KEY REFERENCES public.article (id) CHECK (article_id > 0),
    views integer NOT NULL CHECK (views > 0)
);
CREATE INDEX article_read_total_rank ON public.article_read_total (views DESC, article_id DESC);

CREATE TABLE public.site_traffic_daily (
    day_utc date NOT NULL CHECK (isfinite(day_utc)),
    region text NOT NULL CHECK (region ~ '^([A-Z]{2}(-[A-Z0-9]{1,3})?|unknown)$'),
    is_bot boolean NOT NULL DEFAULT false,
    views bigint NOT NULL CHECK (views > 0),
    PRIMARY KEY (day_utc, region, is_bot)
) WITH (fillfactor = 80);

CREATE TABLE public.site_traffic_daily_summary (
    day_utc date NOT NULL CHECK (isfinite(day_utc)),
    is_bot boolean NOT NULL,
    views bigint NOT NULL CHECK (views >= 0),
    uv_hll bytea NOT NULL CHECK (octet_length(uv_hll) = 4096),
    PRIMARY KEY (day_utc, is_bot)
) WITH (fillfactor = 80);

CREATE TABLE public.site_traffic_hourly (
    hour_utc timestamptz NOT NULL CHECK (isfinite(hour_utc)) CHECK (hour_utc = date_trunc('hour', hour_utc, 'UTC')),
    is_bot boolean NOT NULL,
    views bigint NOT NULL CHECK (views >= 0),
    uv_hll bytea NOT NULL CHECK (octet_length(uv_hll) = 4096),
    PRIMARY KEY (hour_utc, is_bot)
) WITH (fillfactor = 80);

CREATE TABLE public.site_traffic_path_daily (
    day_utc date NOT NULL CHECK (isfinite(day_utc)),
    path text NOT NULL CHECK (octet_length(path) BETWEEN 1 AND 128),
    is_bot boolean NOT NULL,
    views bigint NOT NULL CHECK (views > 0),
    PRIMARY KEY (day_utc, path, is_bot)
) WITH (fillfactor = 80);

CREATE TABLE public.site_traffic_referrer_daily (
    day_utc date NOT NULL CHECK (isfinite(day_utc)),
    channel smallint NOT NULL CHECK (channel BETWEEN 0 AND 3),
    domain text NOT NULL CHECK (octet_length(domain) BETWEEN 1 AND 128),
    views bigint NOT NULL CHECK (views > 0),
    PRIMARY KEY (day_utc, channel, domain)
) WITH (fillfactor = 80);

CREATE TABLE public.site_traffic_client_daily (
    day_utc date NOT NULL CHECK (isfinite(day_utc)),
    device smallint NOT NULL CHECK (device BETWEEN 0 AND 3),
    browser smallint NOT NULL CHECK (browser BETWEEN 0 AND 6),
    is_bot boolean NOT NULL,
    views bigint NOT NULL CHECK (views > 0),
    PRIMARY KEY (day_utc, device, browser, is_bot)
) WITH (fillfactor = 80);

CREATE TABLE public.site_traffic_article_region_daily (
    day_utc date NOT NULL CHECK (isfinite(day_utc)),
    article_id integer NOT NULL REFERENCES public.article (id) ON DELETE CASCADE CHECK (article_id > 0),
    region text NOT NULL CHECK (region ~ '^([A-Z]{2}(-[A-Z0-9]{1,3})?|unknown)$'),
    is_bot boolean NOT NULL DEFAULT false,
    views bigint NOT NULL CHECK (views > 0),
    PRIMARY KEY (day_utc, article_id, region, is_bot)
) WITH (fillfactor = 80);
CREATE INDEX site_traffic_article_region_daily_article ON public.site_traffic_article_region_daily (article_id, day_utc DESC);
