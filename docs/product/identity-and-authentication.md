# Unified Identity, Passkey, MFA, Recovery Key, and Step-Up Authentication

> **Role**: Functional contract
> **Audience**: Security engineers, backend/frontend engineers, and operators
> **Authority**: Implemented in `sql/01-core.sql`, `src/server_domains/identity_endpoints.cpp`, `src/server_domains/identity_extended_endpoints.cpp`, `src/server_domains/admin_governance_endpoints.cpp`, `src/http_public/capabilities_and_snapshot.cpp`, and `src/cli_worker/cli_operations.cpp`.

## 1. Scope & Boundaries

FsusBlogV3 implements a **unified single-account, Passkey-only authentication architecture** shared by readers and administrators under one canonical origin:

- Unified `public.blog_user` (`role IN ('user', 'admin')`), `public.passkey_subject`, `public.passkey_credential` (up to `16` passkeys/user, supporting COSE `-49` ML-DSA-65 alongside `-7`/`-8`/`-257`), `public.passkey_device_pq_key` + `public.passkey_device_pq_enroll` (per-device ML-DSA-65 Passkey binding), `public.user_session`, and `public.admin_sign_in`.
- Single session cookie (`__Host-FsusSession` on HTTPS / loopback proxy; `fsus-v2-session` on loopback HTTP) paired with deterministic `X-Fsus-Admin-Permission-Session` binding.
- 15-action one-time Admin Passkey Step-Up (120 s challenge / 45 s proof across 11 dedicated DB tables).
- TOTP MFA (`EnvelopeV3`-sealed 256-bit `SHA-512` secrets + SHA-384 recovery codes + lockout), RFC 9106 Argon2id peppered Recovery Key issuance/rebind, Persistent Session Refresh (8 h / 30 d / 90 d + 5 s grace + compromise family revocation), reader self-registration, passkey & device PQ key management, admin handle rename, and reader governance.
- **Explicit boundary**: Password and ticket direct sign-in are permanently retired (`POST /api/v2/identity/sign-in.aeds` fails closed with HTTP `401 passkey_required`). Administrator role grants/revocations are **offline CLI only** (`fsusblog-cli admin-identity`).

## 2. Prerequisites & Configuration

| Variable | Default | Effect |
| --- | --- | --- |
| `FSUSBLOG_PUBLIC_ORIGIN` / `FSUSBLOG_PASSKEY_ORIGIN` | unset | Determines WebAuthn RP ID (`host_only`), origin validation, and `__Host-FsusSession` vs `fsus-v2-session` |
| `FSUSBLOG_ADMIN_ENABLED` | `1` | When `0`, all admin routes and `require_admin()` fail closed with `404` |
| `FSUSBLOG_READER_REGISTRATION` | `1` | Enables public Passkey reader self-registration |
| `FSUSBLOG_SITE_PERSISTENT_REFRESH` / `FSUSBLOG_SITE_REFRESH` | `1` | Enables persistent refresh cookie rotation |
| `FSUSBLOG_TOTP_KEY_HEX` | unset | 32-byte hex AEAD key required for TOTP MFA (`mfa_totp`) |
| `FSUSBLOG_RECOVERY_KEY_PEPPER_HEX` | unset | 32-byte hex HMAC pepper; unset disables Recovery Key routes (`404`) |

## 3. Behavior Contract

### 3.1 Session Model, Cookie & `X-Fsus-Admin-Permission-Session`

- **Issuance**: Passkey login (`POST /api/v2/identity/passkey/login/{begin,complete}.aeds`, COSE algorithms `-49 ML-DSA-65`, `-7 ES256`, `-8 EdDSA`, `-257 RS256`) creates an **8-hour** `user_session` (storing SHA-384 of the 32-byte random cookie token) and—when `role = 'admin'`—records a row in `public.admin_sign_in` (history up to `50` entries via `GET /api/v2/admin/identity/sessions/history.aeds`). When the user has active per-device ML-DSA-65 keys enrolled (`passkey_device_pq_key`), Passkey login and Step-Up ceremonies fail closed unless a valid `X-Fsus-Device-Pq-Sig` ML-DSA-65 signature over the ceremony challenge accompanies the WebAuthn assertion (enforced automatically by `web/src/Contracts/pq-device-key.ts`, with recovery via `POST /api/v2/identity/device-pq-keys/recover`).
- **Validation Cache (`SessionProjection`)**: 16-shard LRU (`65,536` entries max) caching reader sessions for `15 s`, admin sessions for `5 s`, and negative lookups for `2 s`. Live SQL always enforces `u.enabled AND s.generation = u.generation AND s.expires_at > clock_timestamp()`.
- **`X-Fsus-Admin-Permission-Session`**: Deterministic `hex(SHA-384("FsusBlog v2 administrator permission session" || session_digest_48B))` returned by session endpoints when `can_author` is true. If a client sends a non-empty `X-Fsus-Admin-Permission-Session` header, any mismatch fails closed with `403`; sensitive handlers with `require_permission_header = true` bypass the 5 s LRU cache and verify live in PostgreSQL.

### 3.2 15-Action Admin Passkey Step-Up

Implemented across 11 dedicated step-up tables (`admin_step_up`, `admin_site_page_step_up`, `admin_article_rollback_step_up`, `admin_appearance_step_up`, `comment_appeal_admin_step_up`, `admin_comment_batch_step_up`, `admin_root_comment_pow_step_up`, `admin_article_trash_step_up`, `admin_reader_governance_step_up`, `admin_site_config_step_up`, `admin_handle_step_up`):

1. **Begin**: Binds `(principal_id, session_digest, generation, action, body_digest = SHA256(encoded_intent), kind = 1)` with a **120-second TTL** (WebAuthn client timeout `60,000 ms`).
2. **Complete**: Rejects `remember_me = true`, atomically consumes `kind = 1`, verifies WebAuthn UV assertion, updates `sign_count`/`backed_up`/`last_used_at`, and stores a one-time 32-byte base64url proof (`kind = 2`) with a **45-second TTL**.
3. **Consume**: Target mutation endpoint requires `X-Fsus-Mfa-Proof` and executes an atomic `DELETE ... WHERE digest=$1 AND principal_id=$2 AND session_digest=$3 AND generation=$4 AND kind=2 AND action=$5 AND body_digest=$6 AND expires_at > clock_timestamp()` requiring `affected_rows == 1` (else HTTP `428 MFA_PROOF_REQUIRED`).

All 15 actions: `ModerateComment`, `PublishSitePage`, `PublishArticleRollback`, `ActivateAppearance`, `ReviewCommentAppeal`, `ModerateCommentBatch`, `DraftArticleRollback`, `ArticleArchive`, `ActivateRootCommentPow`, `RestoreArticleTrash`, `RestoreDeletedPublication`, `PurgeArticleTrash`, `ChangeReaderStatus`, `UpdateSiteConfig`, `RenameAdminHandle`.

### 3.3 TOTP MFA (`mfa_totp`, `mfa_setup`, `mfa_flow`, `mfa_recovery_code`)

- 32-byte (256-bit) TOTP secret sealed with `EnvelopeV3` (HKDF-SHA384 + RFC 8452 AES-256-GCM-SIV, AAD = `user_id`), HMAC-SHA512 (`algorithm=SHA512`), 6 digits, 30 s step, `±1` step window with strictly monotonic `last_step` anti-replay (classical SHA-1 secrets remain accepted for existing enrollments).
- `mfa_flow.kind` (all **5-minute TTL**): `1` setup Passkey step-up challenge -> `2` setup step-up proof (`X-Fsus-Mfa-Proof`, `428` if missing) -> `3` pending login MFA challenge bound to cookie `fsus-v2-mfa-login` -> `4` signed-in challenge (`disable`/`regenerate`) -> `5` verified MFA proof.
- `mfa_setup` allows max `5` failed attempts (`5 min` TTL); completion mints **8** recovery codes (`8×4` uppercase hex groups, SHA-384 stored), increments `blog_user.generation`, rotates current session with `totp_verified_at = now()`, and retires all other sessions.
- **Lockout**: `5` consecutive factor failures trigger a **5-minute lockout**. `POST /api/binary/auth/mfa/recovery/regenerate` issues **10** fresh recovery codes.

### 3.4 Recovery Key (`site_recovery_key`, `site_recovery_flow`, `site_recovery_rebind`)

- Issuance requires Passkey step-up (`site_recovery_flow`: `3 min` challenge / `2 min` proof) and produces `"FSUS-" + base64url(24 random bytes)`, indexed by `HMAC-SHA384(pepper, key)` and verified via RFC 9106 **Argon2id** (`FSUSBLOG_ARGON2_MEMORY_KIB`, default `65536` KiB, floor `>= 16384` KiB; `FSUSBLOG_ARGON2_TIME_COST`, default `3`, floor `>= 2`; `p = 1`, 16 B salt, 32 B tag).
- Progressive lockout: each failure increments `failed_count` (cap `8`), locking for `failed_count * 30 s`.
- Rebind requires Scoped PoW (`site-recovery:<lookup_hex>`), issues a **10-minute** `site_recovery_rebind` row + cookie `fsus-v2-site-recovery`, registers a replacement Passkey (marking `used_at`, bumping `generation`, deleting all sessions), and supports verified removal of the previous Passkey.

### 3.5 Persistent Session Refresh & Compromise Revocation

- Cookie: `__Secure-FsusSiteRefresh` (HTTPS) or `fsus-v2-site-refresh` (HTTP), `Path=/api/v2/identity/refresh; HttpOnly; SameSite=Strict`.
- Lifetimes: **8 h** access TTL, **30 d** (`720 h`) sliding idle TTL, **90 d** (`2160 h`) absolute cap. Emits `X-Fsus-Site-Refresh` and `X-Fsus-Site-Session-Continuity`.
- Rotation (`POST /api/v2/identity/refresh/rotate.aeds`) tombstones the prior `refresh_digest` into `site_session_refresh_tombstone`, rotates access & refresh digests, increments family generation, clears all 11 admin step-up tables for the old session digest, and extends `admin_sign_in.expires_at`.
- **5-second grace vs. compromise**: Re-presenting the immediately previous token within **5 seconds** returns `409 REFRESH_ROTATION_CONFLICT`; replaying any tombstoned token outside that window returns `401 REFRESH_FAMILY_COMPROMISED`, deletes the entire session family, stamps `admin_sign_in.ended_at`, and clears cookies.

### 3.6 Reader Registration, Passkey Management & Admin Governance

- **Reader Self-Registration**: `GET /api/v2/identity/reader-registration/status.aeds`, `POST .../{pow,begin,complete}.aeds` (cookie `fsus-v2-reader-registration`, Scoped PoW `reader-registration:<tok>`) creates `blog_user` (`name = "reader-" + 12hex`, `role = 'user'`).
- **Passkey & Session Management**: Rename/remove Passkeys (cannot delete last Passkey; deleting a Passkey revokes sessions tied to it), 2-stage enrollment of additional Passkeys (cap `16`), session listing & single/bulk revocation, and display name updates (`/api/v2/identity/display-name.aeds`).
- **Admin Handle Rename**: `/api/v2/admin/identity/handle/{step-up/begin,step-up/complete,execute}.aeds` validates `^[a-z][a-z0-9_.-]{0,63}$`, requires `RenameAdminHandle` step-up, idempotently updates `blog_user.name`, and logs to `admin_handle_rename_audit` + `admin_identity_audit`.
- **Reader Governance**: `GET /api/v2/admin/identity/readers.aeds` (24/page keyset pagination, `role='user'` only) and `POST .../readers/status/{step-up/begin,step-up/complete,execute}.aeds` (`ChangeReaderStatus` step-up; disabling bumps `generation` and deletes all active sessions, tickets, challenges, MFA flows, and recovery flows).

## 4. Security & Privacy Boundaries

- All session/ceremony cookies enforce `HttpOnly; SameSite=Strict` (plus `Secure` on HTTPS/`__Host-`).
- Offline `fsusblog-cli admin-identity` is the sole mechanism to bootstrap, promote, demote, rotate Passkey, revoke all sessions, or disable an admin account.
- Every state-changing auth/admin request must pass `verify_same_origin_mutation` and RFC 8470 `Early-Data` checks.

## 5. Verification Entry Points

- `python3 tools/test.py e2e --filter test_01_security_auth --filter test_04_media_exports --filter test_10_pqc_tls_pg` (exercises unified `admin-identity bootstrap|promote|demote`, Passkey register/login, per-device ML-DSA-65 binding/enrollment/recovery, `EnvelopeV3` TOTP `SHA-512` MFA, Argon2id Recovery Key, persistent refresh rotation & compromise revocation, reader self-registration, handle rename, reader governance, and Passkey Step-Up)
