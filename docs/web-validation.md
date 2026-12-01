# Web Build and End-to-End Validation

> **Role**: Frontend verification guide
> **Audience**: Frontend contributors, reviewers, and release engineers
> **Authority**: Authoritative frontend scripts live in `web/src/Web/package.json` and `web/src/Web/vite.config.ts`; serving integration lives in `src/http_public/public_and_media_endpoints.cpp`.

This guide defines the local verification gates for changes touching `web/src/Contracts/` or `web/src/Web/`.

## 1. Static Typecheck & Production Build Gate

Run from repository root whenever modifying TypeScript contracts, Vue components, styles, or Vite configuration:

```sh
pnpm --dir web/src/Web install --frozen-lockfile
pnpm --dir web/src/Web typecheck
pnpm --dir web/src/Web build
```

What this verifies:
- Strict TypeScript + Vue SFC checking via `vue-tsc --noEmit` (`typescript@6.0.2`).
- Fail-closed presence of all 7 bundled `@ozwasyd/fsusui@2.0.0` native Wasm assets inside `vite.config.ts`.
- Production Rollup bundle output into `web/src/Web/dist/` with manual chunks (`authoring-model`, `diagram-primitives`) and zero private `@fsusui/*` leaks.

## 2. Live Integration Against `fsusblog-server`

Start an isolated PostgreSQL 18 database and `fsusblog-server` serving the built bundle (`FSUSBLOG_WEB_DIST_DIR="$(pwd)/web/src/Web/dist"`) or proxied through `pnpm --dir web/src/Web dev`:

- **Public entry & SSR hydration**: Confirm `/`, `/archive`, `/search`, `/article/<id>`, `/about`, `/privacy`, `/guidelines`, `/copyright` render with matching SSR `<meta name="fsus-*">`, zero hydration mismatches, and active `/site-appearance/...` styles.
- **AEDS binary inspection (dev mode)**: In browser DevTools console during `vite dev`, call `__fsusDebug.aeds(true)` (`web/src/Web/src/devDebug.ts`) to log AEDS v2 binary frame types, byte lengths, and `X-Fsus-*` response headers in real time (stripped from production builds).
- **WebSocket wake streams**: Verify live inbox notifications over `WS /api/v2/notifications/inbox/wake`, `/api/v2/admin/identity/inbox/wake`, and `/api/v2/admin/identity/inbox/{id}/wake` (`fsus-inbox-wake.v2`).
- **V3 / V1-Fusion consoles**: Exercise `/admin/shield` (WAF rules, 8-provider security challenges, audit verify), `/admin/ops` (cluster, deployment fence, cache diagnostics, themes/fonts/Vault/plugins), and anonymous comment flows via `v3-zk-comments.ts` ensuring zero `Cookie`/`Authorization` headers leak on anonymous endpoints.

## 3. Rendered Visual & Responsive Acceptance

For any observable UI, layout, theme, or interaction change, static compilation (`typecheck` / `build`) is **not** sufficient acceptance. Inspect real rendered Chromium output (Playwright `@playwright/test@1.59.1` is declared in `web/src/Web/package.json`) across all four viewports/themes:

- **Desktop + Light mode** (`>= 1280px`)
- **Desktop + Dark mode**
- **Mobile + Light mode** (`390×844`)
- **Mobile + Dark mode**

Verify:
1. Zero uncaught console errors, zero unexpected `4xx`/`5xx` network responses, and zero broken Wasm/font/media loads.
2. Clean focus visibility, keyboard navigation, no horizontal overflow or clipped overlays on mobile, and clean locale switching (`zh-CN` / `en` via `contracts/site-locales.json`).
3. Keep Playwright/browser screenshots out of tracked repository docs; never link gitignored local evidence directories from `docs/`.

## 4. Current CI Coverage Note

As tracked in [Release Readiness Matrix](releases/readiness.md) and [CI Guide](development/ci.md), `.github/workflows/ci.yml` currently runs C++23 ThinLTO builds, 42 native selftest suites, PostgreSQL 18 EXPLAIN benchmarks, PostgreSQL 18 backend E2E, and `tools/check-docs.py`. Adding automated `pnpm --dir web/src/Web` build checks and browser Playwright E2E jobs to CI remains a release-exit gate.
