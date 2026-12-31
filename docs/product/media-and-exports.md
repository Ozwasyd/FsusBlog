# Private Media, Public Article Media, and Multi-Format Document Exports

> **Role**: Functional contract
> **Audience**: Backend/frontend engineers and site operators
> **Authority**: Implemented in `src/core/image.cpp{,m}`, `src/core/image_vp8l.cpp`, `src/core/zip.cpp{,m}`, `src/http_public/public_and_media_endpoints.cpp`, `src/server_domains/media_and_export_endpoints.cpp`, `src/server_domains/v1_plugins_themes_vault_ssr_endpoints.cpp`, `data/pdf-render.py`, and `data/linux-pdf-fonts.conf`.

## 1. Scope & Boundaries

Covers end-to-end image asset ingestion, resumable uploads, draft preview tickets, immutable published article media streaming, synchronous and asynchronous document exports (Markdown, HTML, DOCX, EPUB, PDF), and bulk content ZIP import/export.

## 2. Prerequisites & Configuration

| Variable / File | Default | Effect |
| --- | --- | --- |
| `FSUSBLOG_PRIVATE_MEDIA_ROOT` | `<data_dir>/private-media` | Dedicated `0700` directory for uploaded private images |
| `FSUSBLOG_PUBLIC_MEDIA_ROOT` | `<data_dir>/public-media` | Dedicated directory for content-addressed published media |
| `FSUSBLOG_PRIVATE_MEDIA_RESUMABLE` | `1` | Enables chunked resumable upload endpoints (`X-Fsus-Private-Media-Resumable: 1`) |
| `FSUSBLOG_DOCUMENT_EXPORTS` | `1` | Enables async export worker (2 s tick) and requires `author_document_export` table |
| `FSUSBLOG_PDF_TOOL_ROOT` / `FSUSBLOG_PDF_TOOL_SHA256` | `""` / `""` | Enables OS-sandboxed Python WeasyPrint PDF renderer (`data/pdf-render.py`); falls back to built-in C++ Type1 Helvetica PDF generator if unset |
| `sql/optional/private-media-import-origin.sql` | Optional | Adds offline/CLI import provenance tables (`private_media_import`, `article_revision_media_import`); no HTTP endpoint exists |

## 3. Behavior Contract

### 3.1 Private Media Normalization, CRUD & Resumable Uploads

- **Pure-C++ Image Validation (`fsus.image`)**: Enforces `MaxImageBytes = 20 MiB` (`20,971,520 B`), `MaxDimension = 8192 px`, and `MaxPixels = 16,000,000`. Decodes, strips metadata, and re-encodes deterministically:
  - `1 = PNG`: non-interlaced RGBA PNG (rejects APNG `acTL`/`fcTL` and non-TopLeft `eXIf`).
  - `2 = JPEG`: Q90 baseline JPEG (rejects non-TopLeft EXIF, forces opaque alpha).
  - `3 = Static WebP (VP8L lossless)`: rejects animated WebP (`ANIM`/`ANMF`/`VP8X` bit `0x02`) and non-TopLeft EXIF; enabled when `private_media` CHECK constraint allows `<= 3` (`X-Fsus-Private-Media-WebP: 1`; toggleable via `fsusblog-cli media-webp schema`).
- **Core Routes**:
  - `GET /api/v2/media/list.aeds` (50/page, `before` UTC Unix ms + `beforeId`; executes via parked `deferred_work` + `PgQueryScheduler` on HTTP/1.1 & HTTP/2).
  - `POST /api/v2/media/upload.aeds` (requires `Content-Length`, `X-Fsus-Client-Mutation-Id`, `?name=`).
  - `POST /api/v2/media/{id}/remove.aeds` (`409` if referenced by `article_revision_media` or `article_publication_media`; 2-phase delete `phase 1 -> 2 -> unlink -> 3` with 30 s background orphan GC).
  - `GET|HEAD /api/v2/media/raw/{id}` (HTTPS or loopback only, rejects `Range`, hides missing/unauthorized errors as `404`, streams via `sendfile`).
- **Resumable Uploads**:
  - `POST /api/v2/media/resumable/begin.aeds` (`X-Fsus-Client-Mutation-Id`, `X-Fsus-Private-Media-SHA256`, `partSize` `64 KiB..2 MiB` default `512 KiB`, **1-hour TTL**).
  - `GET /api/v2/media/resumable/{id}/status.aeds`, `POST|PUT .../parts/{part:int}.aeds` (`part` `0..319`, `<= 2 MiB/part`, SHA-384 verified), `POST .../{finalize,cancel}.aeds`.
  - Finalization validates the manifest length before reserving one exact-sized buffer, appends ordered part rows directly during the single PostgreSQL read pipeline (validating consecutive part numbers and remaining capacity before copying), and releases its database connection immediately afterward. It verifies final length and constant-time SHA-384, normalizes, and writes the image without a pooled connection, then reacquires one for the fenced, idempotent commit.

### 3.2 Draft Media, Preview Tickets & Immutable Public Article Media

- **Draft Attachment & Covers**: `GET /api/v2/authoring/draft/{id:int}/media.aeds` issues **90-second** 91-char HMAC-SHA256 preview tickets (headers `X-Fsus-Article-Cover`, `X-Fsus-Article-Publish-Images: 1`, `X-Fsus-Article-Publish-Cover: 1`). Mutations: `POST /api/v2/authoring/draft/{media,cover,publish-images}.aeds` (max `32` assets). Preview bytes served at `GET|HEAD /api/v2/media/draft-preview` (Bearer 91-char ticket or `?id=`).
- **Public Published Media**:
  - Publication handlers (manual publish, scheduled publish, publish-images, and administrative rollback/restore) read an authorized manifest of `phase = 1` attached assets before opening a protected transaction. Text-only articles and republishes whose content-addressed blobs already exist in `FSUSBLOG_PUBLIC_MEDIA_ROOT` skip staging without dropping their pooled connection. When missing blobs exist, the handler releases its PostgreSQL connection first, streams each missing private blob in bounded `64 KiB` chunks into private `0700` `FSUSBLOG_PUBLIC_MEDIA_ROOT/.staging/stage-<instance>-<rand>-<hash16>.tmp` (`0600`, `O_CREAT|O_EXCL|O_NOFOLLOW`), verifies exact length and constant-time SHA-384, and calls `fsync_data()`.
  - After reacquiring a connection and entering `run_protected`, the handler re-verifies the publication lease, actor, revision, attachment set, `phase = 1`, hashes, and lengths. Remaining filesystem work inside the protected transaction is bounded strictly to O(1) metadata operations: `stat_no_follow` checks, `linkat` (treating `EEXIST` from a racing publisher on the same content hash as an intact no-op, with `renameat` fallback where hardlinks are unsupported) plus unlinking the consumed `.staging/` temp name, and at most one `fsync_dir()` on `FSUSBLOG_PUBLIC_MEDIA_ROOT` when at least one new blob was linked, followed by the ordered `article_publication_media` and `article_publication_cover` pipeline.
  - **Explicit failure & recovery protocol**: Any abort before installation (revision conflict, asset removal, lease loss, disk failure) unlinks un-installed `.staging/` temp files via RAII without exposing unpublished bytes. Because a PostgreSQL rollback cannot undo a completed `linkat`/`renameat`, finalized content-addressed `<hex96>` blobs are never unlinked on database rollback (protecting concurrent publishers and uncertain commits, while remaining unreachable publicly unless referenced by a committed `article_publication_media` row in `PublicSnapshot`). Abandoned `.staging/stage-*.tmp` files from crashed/restarted instances or expired attempts are swept safely on startup (after exclusive lease handoff drain) and during `run_media_orphan_gc_tick()` without touching finalized public blobs.
  - `GET /api/v2/public/articles/{id:int}/{publication:long}/media.aeds` reads the ordered manifest directly from `PublicSnapshot` (zero DB queries). The reactor and a worker both borrow the preencoded frame through the snapshot RCU pin.
  - `GET|HEAD /public-media/{id:int}/{publication:long}/{digest}` streams from `FSUSBLOG_PUBLIC_MEDIA_ROOT` via `sendfile` (`pread_exact` on HTTP/2 & HTTP/3) with `Cache-Control: public, max-age=31536000, immutable`, ETag/`304`, **1 MiB** unpaced burst followed by **8 MiB/s** pacing in `64 KiB` chunks, and inter-chunk revocation checks (`lease.is_current() && publications.is_current_raw(expected_snap)`). Offline verification/recovery: `fsusblog-cli article-public-media <verify|rebuild>`.

### 3.3 Document Exports (Synchronous, Asynchronous, PDF Sandbox & Bulk ZIP)

- **Synchronous Exports**: `GET /api/v2/authoring/draft/{id:int}/export.{md,html,docx,epub,pdf}` (`?revision=&sourceRevision=`).
- **Async Export Tasks**:
  - `POST /api/v2/authoring/document-exports/create.aeds` (`format`: `1=HTML`, `2=PDF`, `3=DOCX`, `4=EPUB`; **30-minute** expiry; optional `X-Fsus-Export-Attachment` embeds up to `4` private images `<= 512 KiB` each).
  - `POST /api/v2/authoring/document-exports/{cancel,download}.aeds` (supports raw artifact or `application/vnd.fsus.document-export-receipt{.v2}+json` via `Accept`), `GET .../document-exports/{id:int}/tasks.aeds` (latest `4` unexpired tasks).
  - Dedicated `export_worker` (`2 s` tick, max `2` jobs/tick, `4 MiB` output cap) performs rendering and hashing outside PostgreSQL leases and fences write-back on `(attempt_timestamp, running_state, expiry)` so cancelled/abandoned workers cannot commit stale results.
- **Sandboxed WeasyPrint PDF Renderer (`data/pdf-render.py` & `data/linux-pdf-fonts.conf`)**:
  - The async exporter invokes `${FSUSBLOG_PDF_TOOL_ROOT}/bin/python3` with `data/pdf-render.py` under `sys::run_sandboxed_subprocess`. It resolves the renderer, script, font and scratch paths against the server working directory before launching the worker from scratch.
  - The launcher sets `deny_network=true`, `deny_host_files=true`, `RLIMIT_CPU=8 s`, `RLIMIT_AS=512 MiB`, a `10 s` wall timeout and a `4 MiB + 64` output limit. `RatePolicy::PdfExport` allows `6/s` with `2` permits.
  - The script checks loopback network denial, WeasyPrint `== 66.0`, glyph coverage (`pdf-glyphs`), `MAX_HTML = 384 KiB`, `MAX_IMAGES = 4`, `MAX_IMAGE_BYTES = 512 KiB` and `MAX_IMAGE_PIXELS = 4M`. It blocks external URL fetches and emits `FSUS-PDF-1\n` followed by an A4 PDF (`1..48` pages, `<= 4 MiB`).
  - On macOS, the server passes the font source, expected SHA-256 digest and scratch directory through positional arguments. The worker verifies the digest and copies the font into scratch.
  - On Linux, install `bubblewrap` and `libseccomp.so.2` on a host that permits Bubblewrap namespaces (on Ubuntu 24.04 hosts with `kernel.apparmor_restrict_unprivileged_userns = 1`, allow `/usr/bin/bwrap` user namespaces via an AppArmor profile granting `userns,`). Install the HarfBuzz subset library (`libharfbuzz-subset0` on Ubuntu 24.04) so WeasyPrint can subset CJK fonts within the worker time budget. The server mounts the font and `data/linux-pdf-fonts.conf` read-only under `/render`, gives fontconfig a writable cache in the job's scratch directory, and invokes the script without positional arguments. Before reading the document, the worker installs seccomp rules denying network sockets and process execution, checks the read-only font configuration mount even when file permissions deny writes, and verifies the mounted font against `FSUSBLOG_PDF_TOOL_SHA256`. Sandbox or digest failures select the built-in PDF fallback.
- **V1-Fusion Bulk Export/Import**:
  - `GET /api/binary/author/content/export` runs on isolated `bulk_export_work` (3 threads, queue 6, shared `256 MiB` `BulkSendBudget`), streaming deterministic ZIP (`application/zip`).
  - `GET /api/binary/author/articles/{articleId:int}/export` (`text/markdown`) and `POST /api/binary/author/articles/import` (accepts ZIP `PK\x03\x04` or JSON/AEDS).

## 4. Security & Privacy Boundaries

- All filesystem opens use `O_NOFOLLOW` to block symlink traversal; `FSUSBLOG_PRIVATE_MEDIA_ROOT` and `FSUSBLOG_PUBLIC_MEDIA_ROOT` must be distinct directories.
- Private media raw downloads never leak existence (`404` on auth/missing) and disallow HTTP `Range` probing.
- ZIP ingestion enforces ZipSlip path sanitization, entry count caps, and uncompressed-byte bomb caps (`fsus.zip`).

## 5. Verification Entry Points

- `python3 tools/test.py native --filter 'engines.zip_image_js'`
- `python3 tools/test.py e2e --tier full --filter test_04_media_exports --filter test_09_concurrency_faults` (covers private/resumable/WebP/public media, DOCX/EPUB/PDF async exports, paused-export cancellation & fencing, 1-slot pool media contention, and shared H1/H2 bulk ZIP export queueing)
- `python3 tools/test.py pg-int --filter 'pg.public_media_projection'`
