# Authoring Workspace, Revisions, Properties, Canvas, and Governance

> **Role**: Functional contract
> **Audience**: Full-stack engineers and maintainers
> **Authority**: Implemented in `sql/01-core.sql`, `sql/02-authoring.sql`, `sql/05-v1-fusion.sql`, `src/server_domains/authoring_community_admin_endpoints.cpp`, `src/server_domains/authoring_extended_endpoints.cpp`, `src/server_domains/admin_governance_endpoints.cpp`, and `src/server_domains/v1_plugins_themes_vault_ssr_endpoints.cpp`.

## 1. Scope & Boundaries

Covers the entire private authoring lifecycle for authenticated administrators (`role = 'admin'`), including multi-pane workspace state, revision history and scheduling, admin rollback/archive/trash purge governance, 8-type structured properties, saved views, 10k-node Canvas graphs with portable bundles, and V1-Fusion article templates/pins/prepublish checks.

## 2. Prerequisites & Configuration

- Requires `FSUSBLOG_ADMIN_ENABLED=1` and an authenticated `role = 'admin'` session on canonical `FSUSBLOG_PUBLIC_ORIGIN`.
- Authoring metadata and Canvas live in `sql/02-authoring.sql` (41 tables); core article/revision/publication/governance tables live in `sql/01-core.sql`; templates & pins live in `sql/05-v1-fusion.sql` (`v1_article_template`, `v1_article_pin`).

## 3. Behavior Contract

### 3.1 Draft Editing, Publishing, Revisions & Scheduled Publishing

- **Workspace & Draft CRUD**:
  - `GET /api/v2/authoring/session.aeds`, `GET /api/v2/authoring/articles.aeds` (owner-scoped, 20/page), `GET /api/v2/authoring/draft/{id:int}.aeds`.
  - `GET /api/v2/authoring/draft/{id:int}/taxonomy.aeds` reads the owned draft's current revision, category ID, and ascending tag IDs in one PostgreSQL statement. A missing category uses ID `0`.
  - `POST /api/v2/authoring/save.aeds`: Supports full `ArticleCommand` plus incremental `ArticleBodyInsertionCommand`, `ArticleBodyInsertionsCommand`, and `ArticleBodyEditsCommand` (max `8` ops/edges), logging `article_body_insertion`. Save and Publish share Markdown budget validation (`<= 1 MiB`, `<= 2,000,000` work units, `<= 2,048` headings). The handler returns HTTP `422` when Markdown validation reports a budget error.
    Saves bind the title and body once. Draft creation uses the generated article ID for the initial revision and idempotency receipt in one statement. Updates write the revision, inherited metadata, optional edit journal, draft projection, and receipt in one ordered PostgreSQL batch. Only updates that record an edit journal fetch the previous body.
  - `POST /api/v2/authoring/{publish,retract,delete,restore,rollback,taxonomy/assign,rights,summary}.aeds`: Publishing binds the title and body once for the new revision and uses that revision for the article projection and idempotency receipt. It materializes published media, signs Native Publication Proof v2 (when signing keys are configured), appends to the transparency log, and calls `publications.refresh_coalesced()`.
- **Draft Rights and Summary** each lock the owned draft, validate its revision, and write the new revision, inherited metadata, and draft projection in one PostgreSQL pipeline. Rights returns the stored policy. Summary stores an empty value as SQL NULL and returns the full draft from the projection update.
- **Revision History**: `GET /api/v2/authoring/draft/{id:int}/revisions.aeds` (20/page, 54-char HMAC cursor) and `GET .../revisions/{sourceRevision:long}.aeds` (`?map=metadata|body-insertion|body-chain|body-edit|properties` or full diff). The metadata comparison reads both revisions' summaries, categories, ordered tags, and cover coordinates with the owner check in one PostgreSQL statement.
- **Scheduled Publishing**: `GET|POST /api/v2/authoring/draft/{id:int}/schedule.aeds` (POST `/api/v2/authoring/schedule.aeds`). `BackgroundWorkers` polls every `2 s`, claims up to `5` due schedules via `FOR UPDATE SKIP LOCKED`, signs receipts before acquiring the singleton transparency head lock, commits in one ordered pipeline, and triggers `request_background_refresh()`.
- **Workspace Layout, Recovery & Recent Opens**:
  - `GET /api/v2/authoring/recovery-scope.aeds` (`authoring_recovery_site` site UUID for IndexedDB draft recovery).
  - `GET|POST /api/v2/authoring/workspace{,/layout,/groups}.aeds` (max `100` tabs across primary+secondary panes, optimistic CAS on revision).
  - `GET|POST /api/v2/authoring/recent-opens.aeds` (20/page, 64-char HMAC cursor).

### 3.2 Admin Article Rollback, Archive, Trash Governance & Taxonomy

All high-impact admin mutations are protected by dedicated **45-second one-time Passkey Step-Up** actions (`AdminStepUpAction`):

- **Published Rollback**: `/api/v2/admin/identity/articles/rollback/{available,preview,step-up/begin,step-up/complete,execute}.aeds` (`PublishArticleRollback`, reason `>= 8 B`).
- **Draft Rollback**: `/api/v2/admin/identity/articles/rollback-to-draft/{available,step-up/begin,step-up/complete,execute}.aeds` (`DraftArticleRollback`).
- **Archive / Republish**: `/api/v2/admin/identity/articles/archive/{available,page,preview,step-up/begin,step-up/complete,execute}.aeds` (`ArticleArchive`, `target_status` `2=publish` / `3=archive`).
- **Trash Restore & Deleted Publication Restore**: `/api/v2/admin/identity/articles/trash/{restore,publication}/*` (`RestoreArticleTrash`, `RestoreDeletedPublication`).
- **Trash Purge**: `/api/v2/admin/identity/articles/trash/purge/*` (`PurgeArticleTrash`):
  - Blocked if referenced by `canvas_node` or `canvas_link_plan`.
  - Executes `ArticleTrashPurgeDisposition::HardDelete` (`1`) across 28 tables if the article was never published, commented on, read-tracked, or audited; otherwise executes `SealLedgerRetained` (`2`), setting `purged_at` and purging search/schedule/recent-open rows while preserving immutable audit/publication ledgers.
- **Draft Taxonomy Assignment**: After locking the owned draft and checking its revision, the command copies its title, body and summary inside PostgreSQL. The new revision inherits rights, media and the cover, sets the requested category and tags, and advances the draft in one PostgreSQL pipeline.
- **Admin Taxonomy**: 14 routes under `/api/v2/admin/identity/taxonomy/{categories,tags}/*` supporting dependency inspection (`?dependency=<id>`), PoW-gated creation/metadata editing, and deletion (`409` if active or retained references exist).

### 3.3 Structured Properties (8 Types) & Saved Views

- **8 Value Types (`0..7`)**: `0=text`, `1=number`, `2=boolean`, `3=date`, `4=single-select`, `5=multi-select`, `6=article-reference`, `7=url` (sentinel tags `-2=missing`, `-1=null`).
- **Budgets**: `25` items/page, max `32` select options per definition, max `16` batch value mutations, max `4` filter query conditions, 48-char HMAC query cursor.
- **Routes**: `GET|POST /api/v2/authoring/properties/schema.aeds` (create/rename/deprecate/restore + `searchEligible`/`sortable`), `POST .../properties/{definition,workspace,editor,text,values,filter/definition,filter/articles}.aeds`, `GET .../properties/filter/catalog.aeds` (`?projection=1`).
- **Saved Views**: `GET|POST /api/v2/authoring/saved-views.aeds` (`1=Save`, `2=Rename`, `3=Retire`; 25/page, max `1,000`), `POST .../saved-views/run.aeds`, `GET|POST .../saved-views/placement.aeds` (`4=Pin`, `5=Unpin`, `6=SetDefault`, `7=ClearDefault`, `8=MoveBefore`).

### 3.4 Canvas Graph Workspace, Link Transactions & Portable Bundles

- **Graph Model**: Nodes (`0=Article`, `1=Heading`, `2=Block`, `3=Note`, `4=Group`) and edges (`0=Informal`, `1=ExplicitReference`).
- **Transactional Link Creation**: `POST /api/v2/authoring/canvas/link/preview.aeds` stages a **5-minute** `canvas_link_plan` bound to the active session; `POST .../canvas/link/confirm.aeds` commits atomically.
- **Writes & Undo/Redo**: `POST /api/v2/authoring/canvas/documents/write.aeds` supports `Create`, `Edit`, `Delete`, `Undo`, and `Redo` (max `64` changes/command, backed by `canvas_history_patch` / `canvas_history_transition`). Reads paginate at `32` nodes / `64` edges per page (`/canvas/documents/{id:guid}.aeds`, `.../history.aeds`, `.../references/{nodeId:guid}.aeds`).
- **Portable Bundles**: `GET .../canvas/documents/{id:guid}/bundle` downloads `application/vnd.fsus.canvas+json` (`canvas.fsuscanvas`); `POST .../canvas/bundles/{plan,execute}.aeds` accepts raw JSON or ZIP containing `canvas.json` (max `3.5 MB`).

### 3.5 V1-Fusion Templates, Pins, Prepublish Check & Preview

- **Templates**: `GET|POST /api/binary/author/templates`, `DELETE /api/binary/author/templates/{id}` (`v1_article_template`).
- **Article Pins**: `GET /api/binary/author/pins`, `GET|POST|DELETE /api/binary/author/articles/{articleId:int}/pin` (`v1_article_pin`, reflected in `/api/public/navigation-snapshot.aeds`).
- **Prepublish Check & Preview**: `POST /api/binary/author/prepublish-check` and `POST /api/binary/author/preview` (renders safe Markdown preview via `fsus.markdown`).

## 4. Security & Privacy Boundaries

- All `/api/v2/authoring/*`, `/api/v2/admin/identity/*`, and `/api/binary/author/*` routes enforce `admin_only_origin = true` and `FSUSBLOG_ADMIN_ENABLED=1` (`404` fail-closed otherwise).
- Destructive governance operations require one-time 45 s Passkey Step-Up bound to the SHA-256 of the exact command payload, preventing replay across articles or dispositions.
- Never-published vs. published trash purge preserves tamper-evident transparency/publication history (`SealLedgerRetained`).

## 5. Verification Entry Points

- `python3 tools/test.py e2e --tier full --filter test_04_media_exports --filter test_08_v1_ops_plugins --filter test_09_concurrency_faults` (covers drafts, revisions, scheduled publishing, scheduled head batch & concurrent publish contention, rollback/archive/trash purge, 8-type properties, saved views, Canvas bundles, templates, and pins)
