# PostgreSQL 18 Schema Reference

> **Role**: Technical reference
> **Audience**: DBAs, backend engineers, and maintainers
> **Authority**: Authoritative DDL lives in `sql/01-core.sql`, `sql/02-authoring.sql`, `sql/03-community.sql`, `sql/04-operations.sql`, `sql/05-v1-fusion.sql`, and `sql/optional/private-media-import-origin.sql`, embedded into `fsus.resources` via `tools/embed_resources.py` and verified read-only by `src/pg_storage/lease_and_schema.cpp`. SQL file coverage is enforced by `python3 tools/check-docs.py`.

FsusBlogV3 targets **vanilla PostgreSQL 18** with **195 core + V1-Fusion tables** applied by `fsusblog-cli apply` (`sql/01..05`) plus **2 optional tables** in `sql/optional/` (**197 tables total** across 6 SQL files). All persistent cryptographic digest columns use **48-byte SHA-384** (`bytea(48)` / 96-char lowercase hex).

## 1. SQL File Inventory

| SQL File | Embedded Resource | Tables | Scope |
| --- | --- | --- | --- |
| `sql/01-core.sql` | `sql_01_core` | `58` | Schema marker, fenced lease epoch (`instance_lease_state`), unified identity/Passkey/per-device ML-DSA-65 binding/MFA/Argon2id Recovery/Refresh/Admin Step-Up, articles, taxonomy, scheduling, rollback/trash, SHA-384 publication canonicals, ML-DSA-65 proofs & transparency log |
| `sql/02-authoring.sql` | `sql_02_authoring` | `43` | Authoring workspace, recovery scope, recent opens, saved views, 8-type properties, author full-text search index, Canvas graph/history/links, private & public media (SHA-384), per-article piecewise waveform backdrops (`article_revision_backdrop`, `article_publication_backdrop`), async document exports |
| `sql/03-community.sql` | `sql_03_community` | `39` | Private inbox & admin queue, comments, moderation logs/claims/batches, author edit/delete/appeals (dual-control), reports, root PoW policy & consumed proofs, site subscriptions |
| `sql/04-operations.sql` | `sql_04_operations` | `20` | Signed appearance activation (96-hex SHA-384), site page editor, runtime site config overrides, article read-proof totals/hourly/dwell, multi-dimensional cookieless site traffic analytics (daily/hourly HLL UV, regions, per-article regions, paths, referrers, clients) |
| `sql/05-v1-fusion.sql` | `sql_05_v1_fusion` | `35` | Strictly additive V1-Fusion extensions: PQ ML-DSA-65 + SHA-384 mix-pool anonymous comments, content filters & ML-DSA-65 signed anti-spam models, regional legal moderation, WAF & 8-provider challenges, SHA-384/HMAC-SHA384/ML-DSA-65 audit, RUM/cluster/deployment fence, JS+Lua plugins, themes/fonts/customization, templates & pins |
| `sql/optional/private-media-import-origin.sql` | `sql_opt_private_media_import_origin` | `2` | Optional offline/CLI private media import provenance (`private_media_import`, `article_revision_media_import` + `private_media.import_origin_id`) |
| **Total** | **6 files** | **197** | **195 applied by `fsusblog-cli apply` + 2 optional** |

## 2. Read-Only Schema Admission Invariants

Every startup of `fsusblog-server` (and `fsusblog-cli verify`) executes `pg::verify_current_schema` inside a `REPEATABLE READ READ ONLY` transaction (`SET LOCAL search_path TO pg_catalog`):

1. `session_replication_role` must equal `'origin'`.
2. Namespace `fsus_legacy_candidate` must not exist.
3. Every persistent `public.*` table parsed from embedded `sql/01..05` must exist (filtering out `author_document_export` when `document_exports = false` and `admin_*` tables when `admin_identity = false` / `FSUSBLOG_ADMIN_ENABLED = false`).
4. Zero user-defined triggers, rules, Row-Level Security (RLS) policies, or table inheritance may exist on `public` tables.
5. `public.v2_schema` must contain exactly one row with `singleton = true, version = 1`.
6. `public.article_revision.author_summary` column must exist.
7. `public.private_media` CHECK constraint matching `%<=3%` is inspected to report live WebP capability (`X-Fsus-Private-Media-WebP: 1`).
8. `public.article_publication_cover.content_hash` must be a non-null `bytea` column. Rebuild a pre-release database that uses a UUID cover column with the matching CLI and authoritative schema.

## 3. Complete Table Catalog by SQL File & Functional Domain

### 3.1 `sql/01-core.sql` (58 Tables)

- **Schema Marker & Lease Epoch (2)**: `v2_schema`, `instance_lease_state`
- **Unified Identity, Passkey, Per-Device PQ Binding, Sessions & Refresh (12)**: `blog_user` (covering partial index `blog_user_auth_cover ON (id, generation) INCLUDE (name, role) WHERE enabled`), `login_ticket`, `passkey_subject`, `passkey_credential`, `site_passkey_name`, `passkey_device_pq_key`, `passkey_device_pq_enroll`, `admin_sign_in`, `user_session`, `passkey_challenge`, `site_session_refresh`, `site_session_refresh_tombstone`
- **TOTP MFA & Recovery Key (7)**: `mfa_totp`, `mfa_recovery_code`, `mfa_setup`, `mfa_flow`, `site_recovery_key`, `site_recovery_flow`, `site_recovery_rebind`
- **Admin Governance, Handle Rename & Step-Up (6)**: `admin_identity_audit`, `admin_step_up`, `admin_reader_governance_step_up`, `admin_reader_governance_audit`, `admin_handle_step_up`, `admin_handle_rename_audit`
- **Articles, Revisions, Taxonomy & Metadata Commands (13)**: `article`, `article_revision`, `article_command`, `article_publication`, `blog_outbox`, `category`, `tag`, `tag_url_name`, `article_revision_category`, `article_revision_tag`, `taxonomy_epoch`, `admin_tag_metadata_command`, `admin_category_metadata_command`
- **Rights, Responsibility, Rollback, Trash & Scheduling (13)**: `article_rollback`, `article_revision_rights`, `article_publication_rights`, `article_revision_responsibility`, `article_publication_responsibility`, `admin_article_rollback`, `admin_article_rollback_step_up`, `admin_article_trash_restore`, `admin_article_trash_step_up`, `admin_article_trash_purge`, `article_publication_history`, `article_schedule_receipt`, `article_schedule`
- **Canonical Digests, Publication Proofs & Transparency Log (5)**: `article_publication_canonical` (`canonical_version` `2..4`; v4 binds nullable `backdrop_sha384 bytea(48)` into `content_sha384` and the ML-DSA-65 receipt), `publication_proof_key`, `article_publication_proof`, `article_publication_transparency`, `publication_transparency_head`

### 3.2 `sql/02-authoring.sql` (43 Tables)

- **Workspace, Recovery & Recent Opens (6)**: `authoring_recovery_site`, `article_body_insertion`, `authoring_workspace`, `author_recent_open_collection`, `author_recent_open`, `author_recent_open_receipt`
- **Saved Views (6)**: `author_saved_view_collection`, `author_saved_view`, `author_saved_view_command`, `author_saved_view_default`, `author_saved_view_pin`, `author_saved_view_placement_command`
- **Properties & Revision Snapshots (9)**: `property_schema`, `property_definition`, `property_schema_command`, `property_article`, `property_value`, `property_value_command`, `article_property_snapshot`, `article_property_snapshot_field`, `article_revision_property_snapshot`
- **Author Full-Text Search Index (5)**: `author_text_document`, `author_text_posting`, `author_text_property_document`, `author_text_property_posting`, `author_text_rebuild_job`
- **Canvas Graph, Link Plans & Undo/Redo History (7)**: `authoring_canvas`, `canvas_node`, `canvas_edge`, `canvas_document_event`, `canvas_link_plan`, `canvas_history_patch`, `canvas_history_transition`
- **Private Media, Resumable Uploads, Published Media, Waveform Backdrops & Document Exports (10)**: `private_media`, `article_revision_media`, `article_revision_cover`, `article_revision_backdrop`, `private_media_upload`, `private_media_upload_part`, `article_publication_media`, `article_publication_cover`, `article_publication_backdrop`, `author_document_export`
- `article_publication_cover` stores the 48-byte SHA-384 digest. Its foreign key binds the digest to a gallery row with the same article and publication IDs.
- `article_revision_backdrop` stores revision-scoped authoring JSON (`schema_version`, `source_json`) alongside the baked binary vector pack (`baked_pack <= 5120 B`, `baked_sha384 bytea(48)`); `article_publication_backdrop` freezes only the immutable `baked_pack` and `baked_sha384` per publication without exposing authoring source JSON to readers.

### 3.3 `sql/03-community.sql` (39 Tables)

- **Private Inbox & Admin Queue (9)**: `inbox_conversation`, `inbox_message`, `inbox_command`, `inbox_delivery`, `inbox_event`, `inbox_admin_reply`, `inbox_admin_status`, `inbox_admin_notice`, `inbox_admin_read`
- **Comments, Claims & Moderation (8)**: `comment`, `comment_blocked_region`, `comment_public_handle`, `comment_public_write`, `comment_submit_command`, `comment_moderation_log`, `admin_comment_claim`, `admin_comment_moderation`
- **Comment Author Edit/Delete & Appeals (12)**: `comment_account_owner`, `comment_author_delete_challenge`, `comment_author_deleted`, `comment_author_delete_outbox`, `comment_author_edit_challenge`, `comment_author_edited`, `comment_author_edit_outbox`, `comment_appeal_challenge`, `comment_appeal`, `comment_appeal_decision`, `comment_appeal_event`, `comment_appeal_admin_step_up`
- **Batch Moderation, Notices, Reports, PoW & Subscriptions (10)**: `admin_comment_batch`, `admin_comment_batch_item`, `admin_comment_batch_step_up`, `comment_reply_notice`, `comment_report`, `root_comment_pow_policy`, `root_comment_pow_policy_audit`, `admin_root_comment_pow_step_up`, `scoped_pow_consumed`, `site_subscription`

### 3.4 `sql/04-operations.sql` (20 Tables)

- **Signed Appearance Activation (3)**: `appearance_activation`, `appearance_activation_audit`, `admin_appearance_step_up`
- **Site Page Online Editor (3)**: `site_page_content`, `site_page_publish_audit`, `admin_site_page_step_up`
- **Runtime Site Configuration Overrides (3)**: `site_config_override`, `site_config_audit`, `admin_site_config_step_up`
- **Verified Article Reads & Multi-Dimensional Site Traffic Analytics (11)**: `article_read_hour`, `article_read_dwell`, `article_read_epoch`, `article_read_total`, `site_traffic_daily`, `site_traffic_daily_summary`, `site_traffic_hourly`, `site_traffic_path_daily`, `site_traffic_referrer_daily`, `site_traffic_client_daily`, `site_traffic_article_region_daily` (all timestamp columns across `sql/01..05*.sql` are `timestamptz` stored in UTC; hourly and daily traffic/read buckets use explicit `hour_utc` and `day_utc` columns queried via explicit `AT TIME ZONE 'UTC'`).

### 3.5 `sql/05-v1-fusion.sql` (35 Tables — Strictly Additive)

- **PQ Anonymous Comments & Timed Mix-Pool (8)**: `v1_anon_identity_root`, `v1_anon_credential_epoch`, `v1_anon_revocation_accumulator`, `v1_anon_nullifier`, `v1_anon_issuer_key`, `v1_anon_mix_queue`, `v1_anon_mix_released_ticket`, `v1_anon_comment_meta`
- **Content Filter, Anti-Spam & Multi-Region Legal Moderation (8)**: `v1_filter_dictionary`, `v1_filter_dictionary_version`, `v1_antispam_model`, `v1_region_policy_group`, `v1_region_policy_template`, `v1_region_legal_policy`, `v1_article_comment_policy`, `v1_thread_comment_policy`
- **WAF Shield, Security Challenges & Hash-Chained Audit (8)**: `v1_waf_rule`, `v1_waf_rule_revision`, `v1_waf_ip_list`, `v1_waf_risk_event`, `v1_waf_crawler_cidr`, `v1_security_challenge`, `v1_audit_log`, `v1_audit_checkpoint`
- **RUM, Cluster & Blue/Green Deployment Fence (4)**: `v1_rum_beacon`, `v1_cluster_node` (`fillfactor = 80`), `v1_deployment_release`, `v1_deployment_fence`
- **JS/Lua Plugins, Themes/Fonts/Customization, Templates & Pins (7)**: `v1_plugin`, `v1_theme_registry`, `v1_font_registry`, `v1_customization_profile`, `v1_customization_version`, `v1_article_template`, `v1_article_pin`

### 3.6 `sql/optional/private-media-import-origin.sql` (2 Optional Tables)

- Adds optional `import_origin_id uuid` column to `public.private_media` (mutually exclusive with `command_id`/`request_hash`) and creates `private_media_import` and `article_revision_media_import` for offline/CLI import provenance tracking. There is no online HTTP endpoint for import-origin creation.
