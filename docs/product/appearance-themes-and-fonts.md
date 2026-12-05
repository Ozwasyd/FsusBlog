# Signed Appearance, Theme/Font Registries, and Customization Profiles

> **Role**: Functional contract
> **Audience**: Frontend/backend engineers and site operators
> **Authority**: Implemented in `sql/04-operations.sql`, `sql/05-v1-fusion.sql`, `src/server_domains/proofs_appearance_plugin_endpoints.cpp`, `src/server_domains/v1_plugins_themes_vault_ssr_endpoints.cpp`, and `src/cli_worker/cli_extended_commands.cpp`.

## 1. Scope & Boundaries

FsusBlogV3 supports two complementary appearance mechanisms:

1. **V2 Signed Appearance Activation (`sql/04-operations.sql`)**: Filesystem-staged `.fstheme`/`.css` and `.fsfont`/`.woff2` bundles in `FSUSBLOG_APPEARANCE_ROOT`, verified with fail-closed FIPS 204 **ML-DSA-65** signatures against pinned trust keys (`FSUSBLOG_APPEARANCE_TRUST_KEYS`), sanitized CSS, Passkey Step-Up + Scoped PoW activation, and content-addressed SHA-384 immutable serving under `/site-appearance/*`.
2. **V1-Fusion Theme/Font Registries & Customization Profiles (`sql/05-v1-fusion.sql`)**: Database-managed registries (`v1_theme_registry`, `v1_font_registry`) and versioned draft/published customization profiles (`v1_customization_profile`, `v1_customization_version`).

## 2. Prerequisites & Configuration

| Variable / CLI | Default | Effect |
| --- | --- | --- |
| `FSUSBLOG_APPEARANCE_ROOT` | `""` | Directory scanned for V2 `.fstheme`/`.css` and `.fsfont`/`.woff2`; non-empty enables V2 appearance activation |
| `FSUSBLOG_APPEARANCE_TRUST_KEYS` | `""` | Pinned ML-DSA-65 trust keys (`<keyId>:<hex_pk_1952B>,...`) required to accept signed `.fstheme`/`.fsfont` packages (eliminating self-signed TOFU trust) |
| `FSUSBLOG_EXTENSIONS_DIR` | `<data_dir>/extensions` | Offline CLI registry (`registry.json`) managed by `fsusblog-cli extension` |
| `FSUSBLOG_ADMIN_ENABLED` | `1` | Required for all admin appearance, registry, and customization routes |

## 3. Behavior Contract

### 3.1 V2 Signed Appearance Bundles (`.fstheme` / `.fsfont`)

- **Bundle Scanning (`scan_appearance_catalog`)**:
  - Scans `FSUSBLOG_APPEARANCE_ROOT` with strict bounds: max `2 MiB` standalone file, max `4 MiB` ZIP uncompressed total, max `64` ZIP entries, max `16` catalog items.
  - **Pinned ML-DSA-65 Verification (Fail-Closed)**: ZIP bundles containing `signature.mldsa65` (`3,309 B`) and `public.mldsa65` (`1,952 B`) verify `pqc::mldsa65_verify` over `manifest.json` and check that the public key matches a pinned trust key in `FSUSBLOG_APPEARANCE_TRUST_KEYS` when configured; invalid, untrusted, or partial signature metadata rejects the package fail-closed.
  - **CSS Sanitizer**: Enforces `<= 256 KiB` and blocks `@import`, `javascript:`, `vbscript:`, `expression(`, `behavior:`, `-moz-binding`, `<script`, `</style`, and `url(http`.
- **Admin Activation Flow (8 Routes)**:
  - `GET /api/v2/admin/identity/appearance.aeds`, `GET .../appearance/catalog.aeds`, `GET .../appearance/history.aeds` (default `20`, max `50`), `GET .../appearance/font.aeds?digest=`.
  - Activation requires Scoped PoW (`admin-appearance:<uuid>`) via `POST .../appearance/pow.aeds` AND Passkey Step-Up (`ActivateAppearance`) via `POST .../appearance/{step-up/begin,step-up/complete,apply}.aeds`, recording `appearance_activation` + `appearance_activation_audit` and refreshing `PublicSnapshot`.
- **Public Serving (5 Routes)**:
  - `GET /site-appearance/current.css`
  - `GET /site-appearance/{digest}.css`, `GET /site-appearance/{rev:long}/{digest}.css`
  - `GET /site-appearance/font/{digest}.woff2`, `GET /site-appearance/font/{rev:long}/{digest}.woff2`
  - Digest-addressed routes emit `Cache-Control: public, max-age=31536000, immutable` and ETag/`304`; active stylesheets are injected as `<link rel="stylesheet">` into SSR HTML shells.
- **Offline CLI Inspection**: `fsusblog-cli extension inspect-fstheme <FILE.fstheme|.fsfont>` (`<= 128` entries, `<= 16 MiB`) prints package SHA-384, file list, `manifest.json`, and `mldsa65Verified` (checked against `FSUSBLOG_APPEARANCE_TRUST_KEYS` when set).

### 3.2 V1-Fusion Theme/Font Registries & Customization Profiles

All routes require admin authentication (`admin_only_origin = true`) and accept AEDS-JSON or JSON (`decode_json_or_aeds_body`):

- **Theme Registry (`v1_theme_registry`, `status IN ('installed','active','disabled')`)**:
  - `GET|POST /api/binary/author/ops/themes/registry`, `GET .../themes/registry/{themeId}`.
  - `GET /api/binary/author/ops/themes/activations{,/history,/{scope}}`, `POST .../themes/activations`.
  - Theme CSS validated by `is_safe_theme_css` (`<= 512 KiB`, blocking `javascript:`, `expression(`, `behavior:`, `@import`, `<script`, `</style`, `vbscript:`, `url(data:text/html`).
- **Font Registry (`v1_font_registry`, `status IN ('installed','active','disabled')`)**:
  - `GET|POST /api/binary/author/ops/fonts/registry`, `GET .../fonts/registry/{fontId}`, `GET|POST .../fonts/activations`.
- **Customization Profiles (`v1_customization_profile` & `v1_customization_version`)**:
  - `GET|POST /api/binary/author/ops/customization/profiles`: Stores mutable `draft_json` per profile.
  - `POST /api/binary/author/ops/customization/profiles/{id}/publish`: Publishes an immutable SHA-384-hashed version snapshot with `changeset_json` into `v1_customization_version`.

## 4. Security & Privacy Boundaries

- CSS sanitization prevents external stylesheet exfiltration (`@import`, `url(http`) and script injection (`javascript:`, `</style`, `<script`) in both V2 and V1-Fusion appearance surfaces.
- ZIP extraction rejects ZipSlip (`..` / absolute paths) and enforces entry and byte caps before decompression.
- V2 appearance activation is gated by both Scoped PoW and one-time 45 s Passkey Step-Up.

## 5. Verification Entry Points

- `python3 tools/test.py e2e --filter test_05_integrity_theme_cli --filter test_08_v1_ops_plugins` (covers V2 `.fstheme`/`.fsfont` pinned ML-DSA-65 inspection, activation & immutable serving, plus V1-Fusion theme/font registries and customization profile publish)
