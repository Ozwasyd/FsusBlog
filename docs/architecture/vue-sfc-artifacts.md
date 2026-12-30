# Vue SFC Build Artifacts

> **Role**: Build and serving contract
> **Audience**: Frontend contributors and public snapshot maintainers
> **Authority**: Version 1 registration and output examples in `web/sfc-artifacts/examples/`

## Entry registration

From `web`, run `pnpm build:sfc <registry.json> <output-dir> [entry]`. Omit the entry to build the complete registry. Run `pnpm check:sfc` for the contract fixtures.

A registry is a JSON object with `schema: 1` and an `entries` map. An entry name starts with a lowercase letter and uses lowercase ASCII letters, digits and hyphens. A registration points to a `.vue` file relative to the web root. The resolved file must stay within that root. Use the same command for every registered SFC.

```json
{
  "schema": 1,
  "entries": {
    "reading": {
      "source": "sfc-artifacts/examples/Reading.vue",
      "mode": "static",
      "props": { "eyebrow": { "type": "string", "value": "Archive" } },
      "slots": { "title": "text", "body": "trusted-html" }
    },
    "counter": {
      "source": "sfc-artifacts/examples/Counter.vue",
      "mode": "hydrate",
      "props": { "initial": { "type": "number", "value": 2 } }
    },
    "browser": {
      "source": "sfc-artifacts/examples/Browser.vue",
      "mode": "client",
      "fallback": "Browser controls are available when JavaScript loads."
    }
  }
}
```

Declare build-known props with their JSON type (`string`, `number`, `boolean`, `array`, `object` or `null`) and value. Match the SFC's Vue prop declaration. Props and dependencies may only use public build inputs. Validate the registration and check declared Vue props when rendering SSR entries. Client-only entries validate JSON inputs during the build and apply them when the browser mounts the component. Dependent code can import compiled Vue components, ES modules and Vite-managed CSS and assets. Build data errors identify the entry and field.

| Mode | Build output | Activation |
| --- | --- | --- |
| `static` | SSR fragment and assets | No Vue entry. Use this for content whose behavior works without Vue, such as ordinary links and native disclosure controls. |
| `hydrate` | SSR fragment and matching scoped CSS and client module | Import the client module on intent and call `activate(host)` on the container of just this fragment. |
| `client` | Escaped fallback text and client module with its CSS | Import on intent and call `activate(host)` to replace the fallback locally. Use for components that require browser APIs during setup. |

SSR entries must render deterministically using the declared inputs. Read browser state and install effects only in client lifecycle hooks for hydrated entries. Use client mode for setup that requires browser-only APIs or server/client output that cannot agree. Static entry authors must ensure behavior survives removing Vue. A build cannot prove that arbitrary JavaScript, lifecycle effects, directives or dependencies preserve behavior without the runtime. Visible SSR warnings, render errors, unexpected teleports and invalid slot placement fail the build. Correct the component or register an explicit client fallback. Native Wasm remains available to existing consumers independently of the render mode.

## Server-filled slots

Only static entries accept request-independent public snapshot data. In an SFC, place each declared named slot once in child content. The generator marks the location with `<!--fsus-slot:NAME-->`. The build checks that the marker is an actual HTML comment in ordinary HTML child content and occurs exactly once. Text interpolation, HTML attributes, raw-text/RCDATA elements, SVG, teleports and templates are outside this contract. Server slot names use the entry name grammar.

- `text` accepts UTF-8 text. Escape `&`, `<`, `>`, `"` and `'` before inserting in the child position.
- `trusted-html` accepts balanced HTML from an existing trusted renderer that is valid as a child of the slot's parent. Use the safe public article Markdown renderer for article bodies. Raw Markdown, request text, private data and user-provided HTML are invalid inputs.

The consumer must supply exactly the manifest's slot set. Consume the original template markers in a single pass so inserted content is never interpreted as a template. The [example fragment](../../web/sfc-artifacts/examples/template.html) and [example manifest](../../web/sfc-artifacts/examples/manifest.json) define the handoff without requiring C++ to inspect the SFC's DOM hierarchy.

## Output and cache identity

A release stores `sfc/<entry>/manifest.json` and `sfc/<entry>/template.html` within its web distribution. The manifest gives the schema, entry, mode, HTML path, styles, optional client path and server slot types. File paths are web-root relative. Asset URLs resolve from the site root. `files` maps each emitted path to the lowercase SHA-256 of its bytes. `version` is the SHA-256 of the compact UTF-8 JSON manifest before inserting the version field. Load initial styles in manifest order. The client path is null in static mode. Static registrations may declare a web-root-relative TypeScript `enhancement` and a separate `deferred` module. The enhancement must build as a self-contained entry with no Vue, Vue Router or FsusUI modules and is listed with its initial styles. The `deferred` descriptor lists its independently hashed module and styles. Consumers keep deferred assets out of the initial script and preload tags. The corresponding UI action owns mounting.

Release the template, manifest and matching hashed assets together from an immutable distribution directory. Keep old hashed assets available for the lifetime of cached pages and in-flight requests. Check the schema, declared slots, and file identity before selecting the artifact. Any version change invalidates rendered page artifacts that use it. Existing snapshots retain their captured template and version. Each new snapshot fills the template with only the currently published revision. Draft, preview, authenticated, and personalized data stay out of the shared artifact. Publishing, editing or withdrawing content updates the existing snapshot pipeline without a Vue build. A rollback selects the original Vue entry on the existing article route.

## Public article route

The production web build includes the `public-article` entry. The server admits the matching release once at startup and uses its prepared HTML by default for eligible articles among the newest 32 published articles by creation time, breaking ties by ID. These slots are part of the existing 1,200-article snapshot prewarm. Set `FSUSBLOG_PUBLIC_ARTICLE_SFC_ID` to a positive article ID to select just that article, even outside the usual prewarm window. Set it to `0` to serve the original complete article page. Changes require a server restart or rolling restart of serving instances. The server logs missing, incompatible or inconsistent releases and serves the original shell. Deployments keep earlier hashed assets available while clients or requests can still reference them.

The snapshot renderer fills the `title`, `date`, `coordinate`, `editor-prewarm` and `published-media` text slots. It fills `body` with the same safe Markdown output used for the original article shell and `taxonomy` with escaped category and tag links from the published revision. Prepared SFC responses have a 64 KiB Markdown budget and a 256 KiB uncompressed document budget per article. The 32 slots retain at most 8 MiB of raw SFC HTML per snapshot, plus any smaller gzip copies. Each snapshot chooses one shell per article before publication. When a request has no eligible SFC response it follows the ordinary article path, including the existing cold cache for older articles. Content changes use the published snapshot and require no Vue rebuild.

The optional eighth `article-neighbors` text slot embeds escaped JSON with the previous and next articles from the same snapshot. Each entry is null or an article ID and title pair. Reuse of prepared HTML checks both adjacent IDs and titles. New releases read those pairs from the initial document. Seven-slot releases and restored back-forward cache pages request the live neighbor response. Restored pages bypass the browser HTTP cache because adjacent articles can change while the viewed article keeps its publication ID.

The first reading document may carry the public logo URLs and displayed compliance fields from its publication snapshot. The reader uses this metadata to initialize the header and footer without the SEO and compliance requests. It applies the existing brand and footer URL checks. The optional markup has a 4 KiB budget and must fit within the existing 256 KiB document budget. Article reuse checks the embedded metadata for SFC pages. An older document, missing or incomplete metadata, or a page restored from the back-forward cache uses the live endpoints. Restoration bypasses the browser cache for both reads.

On the initial visit, the reader can read the session through the [authority probe](../reference/api-and-routes.md#42-unified-identity-passkey-mfa-recovery-refresh--admin-identity) while it holds the existing site refresh lock. An anonymous response that confirms the absence of a refresh cookie completes the read without further session or refresh-status requests. With a present refresh cookie, renewal still uses the current lock, status check, and rotation. A missing probe route, unavailable or contended Web Locks, and back-forward cache restoration use the regular session flow.

On the first comment load, that anonymous response can also supply the site's Passkey availability. The reader uses a recognized value in a secure context with `PublicKeyCredential` support and takes the write policy from the comment response. A missing or unrecognized value uses the dedicated availability endpoint. Later comment loads and back-forward cache restoration read the current availability through that endpoint.

The reading entry opens the published comment list or permalink context on arrival, with the existing cursor endpoints. On initial reading the response includes the stylesheet and Vue-free enhancement. It carries the editor module and stylesheet paths as metadata for explicit import. The editor mounts inside its own slot after an action. The native entry shares the intersection and visible dwell proof logic with the Vue route. Articles using Markdown features that need the existing rich renderer use the original route shell.

The server compresses the verified enhancement and initial stylesheets once at startup. The enhancement has a 256 KiB input limit. Initial stylesheets share a separate 256 KiB input budget, including any stylesheet attempted without a smaller gzip result. The server retains both forms for qualifying assets and serves their exact hashed URLs directly from memory. Both forms retain their original MIME types and immutable caching and send `Vary: Accept-Encoding`. HEAD reports the negotiated length without sending a body. Verified WOFF2 files at hashed asset URLs share a separate 96 KiB raw startup budget. Admitted fonts use the same immutable caching and serve identity bytes from memory with matching GET and HEAD lengths. Disabled or inadmissible SFC releases, over-budget or unprofitable files, deferred stylesheets and other assets use the ordinary static file path.

The SFC page emits a desktop image preload for a managed cover whose URL matches the live article ID, publication ID and nonempty content digest. The reader uses the same URL for the cover image. For articles with published media, the reader loads the gallery for the publication already identified in the HTML. The SFC reader skips the ArticleDetail request because it has the published body and taxonomy in the document. Snapshot admission and draft, retraction and publication invalidation use the ordinary public path. A historical cover recorded with the empty-buffer digest uses the original shell. The cover check uses snapshot metadata without reading files on navigation.

Eligible signed-in visits warm the editor by default after initial content and comment or permalink state settle, visible images finish or fall back, and the font set and reader have painted. Automatic warming waits for a browser idle deadline. Deliberate hover or keyboard focus can start the same request after readiness. Speculation requires an unexpired session and a comment policy that permits writing on the article. Guest readers do not speculate on editor assets; their existing sign-in path is unchanged. Hidden tabs, data saving, open reader overlays, and connections reported as 2G or at most 1 Mbit/s skip speculation. Browsers without idle callbacks skip automatic warming. Set `FSUSBLOG_PUBLIC_ARTICLE_EDITOR_PREWARM=0` and restart to disable both idle and intent prewarming while keeping SFC reading and explicit editor loading. Pure reading makes zero Vue requests before readiness and, for guests or with prewarming disabled, for the whole visit.

The browser preloads the module and stylesheet resources one at a time with a low-priority hint. The reader checks foreground work again before sending each resource. Priority is advisory and the browser or network can still share bandwidth with a module transfer that has already started. Explicit activation starts or joins the transfer immediately and owns module evaluation and stylesheet application. The idle path leaves the editor unmounted and the reader interactive.

Explicit activation exposes a local polite loading status while editor assets are pending and gives the status a paint opportunity before mounting. It preserves focus while waiting and respects reduced motion. A failed or timed-out load clears the status, permits retry, and discards late results. A completed warm request can open without waiting for a visual transition.
