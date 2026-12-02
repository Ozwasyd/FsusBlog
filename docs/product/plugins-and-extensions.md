# Plugins, Offline Platform Worker, and Online JS/Lua Runtime

> **Role**: Functional contract
> **Audience**: Plugin authors, security engineers, and site operators
> **Authority**: Implemented in `src/core/js.cpp{,m}`, `src/core/lua.cpp{,m}`, `src/cli_worker/plugin_worker_main.cpp`, `src/cli_worker/cli_extended_commands.cpp`, `src/server_domains/proofs_appearance_plugin_endpoints.cpp`, `src/server_domains/v1_plugins_themes_vault_ssr_endpoints.cpp`, and `src/sys/sys.cpp`.

## 1. Scope & Boundaries

FsusBlogV3 provides **two** zero-dependency plugin execution surfaces, both backed by custom pure-C++23 interpreters with strict quotas and zero access to host I/O, network, clocks, or RNG:

1. **V2 Offline Platform Plugin Execution & Author Preview**: Deterministic ES module subset (`markdown.render.before` only) executed inside the OS-sandboxed `fsusblog-plugin-worker` binary via `fsusblog-cli platform-plugin` or consent-gated `POST /api/v2/authoring/draft/{id:int}/plugin-preview.md`.
2. **V1-Fusion Online JS + Lua Plugin Runtime (`v1_plugin`)**: Database-registered JavaScript (`fsus.js`) and Lua 5.4 subset (`fsus.lua`) plugins gated by **29 canonical hooks**, **17 capability gates**, and automatic quarantine after **5** runtime errors.

## 2. Prerequisites & Configuration

| Variable | Default | Effect & Current Status |
| --- | --- | --- |
| `FSUSBLOG_PLATFORM_PLUGIN_ROOT` | `""` (CLI: `"data/plugins"`) | Directory containing `<pluginId>.mjs` (`<= 256 KiB`, `O_NOFOLLOW`) |
| `FSUSBLOG_AUTHOR_PLUGIN_PREVIEW_ID` | `""` | Default preview plugin ID (fallback `"fsus.markdown-preview"`); non-empty enables `<meta name="fsus-author-plugin-preview" content="1">` |
| `FSUSBLOG_EXTENSIONS_DIR` | `<data_dir>/extensions` | Offline CLI extension registry (`registry.json`) for `fsusblog-cli extension` |
| `FSUSBLOG_PLATFORM_PLUGIN_LINUX` / `FSUSBLOG_PLATFORM_PLUGIN_LINUX_SHA256` | `0` / `""` | Parsed into `ServerCapabilities` *(reserved; not yet enforced in runtime dispatch)* |

## 3. Behavior Contract

### 3.1 V2 Deterministic JS Pure Plugin & Author Preview

- **JS Interpreter Quotas (`fsus.js`)**:
  - `MaxMarkdownBytes = 1 MiB`, `MaxSourceBytes = 64 KiB`, `MaxMemoryBytes = 8 MiB`, `MaxStatements = 50,000`, `MaxRecursionDepth = 32`, `timeoutMs = 1..250 ms` (callers pass `200 ms`), max array elements `65,536`, `RegExp` pattern `<= 1,024 B` / `test()` input `<= 16 KiB`.
  - **Blocked at lex time**: `eval`, `Function`, `import`. **Determinism**: `Date`, `Temporal`, `SharedArrayBuffer`, `Atomics` resolve to `undefined`; `Math.random()` throws `"unavailable"`.
  - **Module Contract**: Only `export default <obj>` with own `id === req.id` and keys strictly within `{"id", "hooks", "activate"}`; sole allowed hook is `"markdown.render.before"`.
- **Two-Step Explicit Author Preview (`POST /api/v2/authoring/draft/{id:int}/plugin-preview.md`)**:
  1. Request `?consent=1` returns `204` with a single-use 64-hex `X-Fsus-Plugin-Consent` token (**90-second TTL**, bound to `admin_id`, `generation`, `session_sha256`, `article_id`, `revision`) plus `X-Fsus-Plugin-{Id,Version,Digest}` (`SHA-256` of script source). `?consent=0` revokes consent.
  2. Execution consumes `X-Fsus-Plugin-Consent`, runs `build/bin/fsusblog-plugin-worker` under `sys::run_sandboxed_subprocess` (`deny_network=true`, `deny_host_files=true`, `RLIMIT_CPU=3 s`, `RLIMIT_AS=128 MiB`, `RLIMIT_FSIZE=32 MiB`, `RLIMIT_NOFILE=64`, wall timeout `4000 ms`, empty env; macOS `/usr/bin/sandbox-exec` Seatbelt; Linux `rlimit` + `PR_SET_NO_NEW_PRIVS` + optional `/usr/bin/bwrap --unshare-net`; falls back to in-process `js::execute_pure_plugin_stdio` if worker binary is absent or fails), and returns UTF-8-safe `text/plain` truncated to **`16,384 B`**.

### 3.2 V1-Fusion Online JS + Lua Plugin Runtime (`v1_plugin`)

- **Routes (5 Admin Endpoints)**:
  - `GET /api/binary/author/plugins` & `GET /api/binary/author/plugins/{pluginId}`
  - `POST /api/binary/author/plugins/install` (installs as `'disabled'`, source `<= 256 KiB`, validates all declared hooks & capabilities against canonical allowlists)
  - `POST /api/binary/author/plugins/{pluginId}/actions`: `enable`, `disable`, `quarantine`, `release` (clears `quarantined`, resets `error_count = 0`, sets `'disabled'`), `update-config`, `test-hook` (runs JS or Lua sandbox with `100 ms` timeout; increments `error_count` on failure and **auto-quarantines at `error_count >= 5`**)
  - `DELETE /api/binary/author/plugins/{pluginId}`
- **Lua 5.4 Subset Engine (`fsus.lua`)**:
  - Quotas: `MaxLuaSourceBytes = 128 KiB`, `MaxLuaInstructions = 150,000`, `MaxLuaMemoryBytes = 8 MiB`, `MaxLuaRecursionDepth = 64`, max `65,536` entries/table, hook timeout `1..1000 ms`.
  - Allowed stdlib (zero `io`/`os`/`package`/`require`/`dofile`/`load`/`debug`/`math.random`): `type`, `tostring`, `tonumber`, `error`, `assert`, `pcall`, `setmetatable`, `getmetatable`, `ipairs`, `pairs`, `string.{len,lower,upper,sub,find,gsub}`, `table.{insert,concat}`, `math.{floor,ceil,abs,sqrt,min,max}`, `json.{encode,decode}`.
  - Exposes `ctx = {pluginId, hook, payload, config, capabilities}` and invokes returned table's `hooks[hook]` or `on_hook(ctx)`.
- **Canonical 29 Hooks**: `markdown.render.{before,after}`, `article.{publish,update,delete,read}.{before,after}`, `comment.{submit,moderate,anonymous}.{before,after}`, `search.query.{before,after}`, `feed.generate.{before,after}`, `sitemap.generate.after`, `waf.request.inspect`, `waf.risk.score`, `auth.{login,logout}.after`, `theme.render.{head,footer}`, `telemetry.rum.ingest`, `cron.tick`.
- **Canonical 17 Capabilities**: `markdown.{read,transform}`, `article.meta.{read,write}`, `comment.{read,filter,moderate}`, `search.query`, `feed.transform`, `theme.inject.{head,footer}`, `waf.{inspect,score}`, `telemetry.read`, `config.read`, `cache.read`, `audit.emit`.

## 4. Security & Privacy Boundaries

- **Factual Signature Boundary**: Neither `fsusblog-plugin-worker`, `platform-plugin`, `plugin-preview.md`, nor `/api/binary/author/plugins/*` currently performs Ed25519 signature verification on JS/Lua plugin scripts (preview binds script integrity via SHA-256 `X-Fsus-Plugin-Digest` in the consent handshake; Ed25519 package verification currently applies to `.fstheme`/`.fsfont` bundles).
- Both JS and Lua engines execute pure deterministic transformations with hard memory, statement/instruction, recursion, and wall-time caps; `fsusblog-plugin-worker` adds OS-level network and filesystem isolation.
- Quarantined V1 plugins cannot execute hooks until explicitly cleared via the `release` action.

## 5. Verification Entry Points

- `python3 tools/test.py native --filter 'engines.*'` (`engines.zip_image_js`, `engines.v1_crypto_redis_js_lua`)
- `python3 tools/test.py e2e --filter test_05_integrity_theme_cli --filter test_08_v1_ops_plugins` (covers V2 author plugin preview consent & execution, CLI `extension` / `platform-plugin`, and V1-Fusion JS/Lua plugin install, hook test, and auto-quarantine)
