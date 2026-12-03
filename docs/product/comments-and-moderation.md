# Public Comments, Scoped PoW, Moderation, and Dual-Control Appeals

> **Role**: Functional contract
> **Audience**: Backend/frontend engineers, moderators, and security auditors
> **Authority**: Implemented in `sql/03-community.sql`, `src/server_domains/authoring_community_admin_endpoints.cpp`, `src/server_domains/comments_extended_endpoints.cpp`, and `src/cli_worker/cli_extended_commands.cpp`.

## 1. Scope & Boundaries

Covers live-queried public comment trees, authenticated reader & admin submissions, Scoped Proof-of-Work (with admin exemption and frozen official badges), author self-edit/delete/appeal, reader reports, single & batch admin moderation, strict dual-control appeals, moderation timelines, and configurable root-comment PoW policies.

- For zero-knowledge anonymous comment submission and Ed25519 self-management, see [ZK Anonymous Comments](zk-anonymous-comments.md).
- For automated Aho-Corasick dictionaries, anti-spam logistic scoring, and regional legal moderation, see [Content Filter and Regional Moderation](content-filter-and-regional-moderation.md).

## 2. Prerequisites & Configuration

| Variable | Default | Effect |
| --- | --- | --- |
| `FSUSBLOG_PUBLIC_COMMENT_SUBMISSIONS` / `FSUSBLOG_PUBLIC_COMMENTS` | `1` | Gates public root comment submissions (`X-Fsus-Comment-Write-Enabled`) |
| `FSUSBLOG_SIGNED_IN_COMMENT_REPLIES` / `FSUSBLOG_COMMENT_REPLIES` | `1` | Gates signed-in comment replies (`X-Fsus-Comment-Reply-Enabled`) |
| `FSUSBLOG_ADMIN_ENABLED` | `1` | Required for admin direct-comment exemption, official badges, and admin moderation endpoints |

## 3. Behavior Contract

### 3.1 Live Public Comment Tree Reads

Comments intentionally query PostgreSQL live (never cached inside `PublicSnapshot`) so moderation hides/deletions take effect immediately:

- `GET /api/binary/comment/{articleId:int}` uses one PostgreSQL pipeline for the `REPEATABLE READ READ ONLY` transaction, local `2 s` statement timeout, bounded `SELECT`, and commit. It fetches `20` root comments per page and up to `3` preview children per root, filters `comment_blocked_region`, and releases the database connection before AEDS encoding.
- `GET /api/binary/comment/{articleId:int}/children/{parentId:long}`: Fetches parent + up to `50` children together (distinguishing absent parent vs. empty list).
- `GET /api/binary/comment/{articleId:int}/context/{commentId:long}` (`?window=2..20`, default `6`): Fetches recursive ancestor chain and both sibling directions in one bounded query.
- `GET /api/binary/comment/{articleId:int}/thread/{rootId:long}`: Thread view (`50` replies/page).

### 3.2 Submissions, Scoped PoW, Admin Exemption & Frozen Official Badges

- **Eligibility**: `GET /api/v2/comments/eligibility/{articleId:int}.aeds` advertises `X-Fsus-Comment-Pow-Exempt: 1` for authenticated admins when `FSUSBLOG_ADMIN_ENABLED=1`.
- **Scoped PoW**: `POST /api/v2/comments/pow-challenge.aeds` and `POST /api/v2/comments/replies/pow-challenge.aeds` issue a 204-byte `PowChallenge` (`difficulty = 12 bits`, TTL from `root_comment_pow_policy`, default `120 s`, 32-hex salt + 43-char base64url HMAC + optional 32-hex `X-Fsus-Pow-Client-Nonce`). Solved proof submitted via `X-Fsus-Pow-Proof` (`FPOW` v1 base64 header, `<= 416` chars) and recorded in `scoped_pow_consumed` to prevent replay.
- **Submission Limits**: `POST /api/v2/comments/submit.aeds` and `POST /api/v2/comments/replies.aeds` enforce max nesting depth **`32`** and max **`500`** direct replies per branch.
- **Admin Direct-Comment Exemption & Official Badges**:
  - When `actor.is_admin && admin_enabled`, submission bypasses Scoped PoW and content screening, writes `moderation_status = 1` (immediately approved), and freezes `author_badge = 'author'` (if `actor.uuid == article.owner_id`) or `'admin'` onto the comment row.
  - Non-admin submissions require Scoped PoW + `screen_comment_content()`, enter `moderation_status = 0` (pending), and carry `author_badge = NULL`.
  - Approved replies trigger `deliver_approved_reply_notice()` to deliver a system inbox notification to the parent comment author.

### 3.3 Author Self-Management & Reports

- **Reports**: `GET /api/v2/comments/report-availability.aeds`, `POST /api/v2/comments/{articleId:int}/{id:long}/report.aeds` (7 canonical reasons: `spam`, `harassment`, `hate`, `privacy`, `illegal`, `misinformation`, `other`; detail `<= 3,000 B`, deduplicated in `comment_report`).
- **Author Eligibility & Challenge**: `POST /api/v2/comments/{articleId:int}/author/eligibility.aeds` (batch up to `100` comments); `POST /api/binary/comment/{id:long}/author/challenge` issues a **5-minute** challenge for `edit`, `delete`, or `appeal`.
- **Edit / Delete / Appeal**:
  - `GET /api/v2/comments/{id:long}/author/edit.aeds` & `POST /api/binary/comment/{id:long}/author/edit`: Enforces a **30-minute** edit window from `created_at`; resets non-admin `moderation_status` back to `0` while keeping admin status `1`.
  - `POST /api/binary/comment/{id:long}/author/delete`: Soft-deletes body while preserving published child replies.
  - `POST /api/binary/comment/{id:long}/author/appeal`: Requires prior adverse moderation (`next_status = 2`) and appeal reason `10..4,000 B`; readers list their appeals at `GET /api/v2/comments/me/appeals.aeds` (`24`/page).

### 3.4 Admin Moderation, Batch Review, Dual-Control Appeals & Root PoW Policy

- **Single Moderation**: `GET /api/v2/admin/identity/comments/queue.aeds` (`24`/page, `X-Fsus-Admin-Moderation-Batch-Enabled: 1`), non-overwriting **2-minute** lock claims (`POST .../comments/claim{,/renew,/release}.aeds`), Passkey Step-Up (`ModerateComment`), and `POST .../comments/decision.aeds` (`1=approve`, `2=reject`).
- **Batch Moderation (`2..20` items)**: `POST /api/v2/admin/identity/comments/moderation/batch/{claim,step-up/begin,step-up/complete,decision}.aeds` (`ModerateCommentBatch`).
- **Strict Dual-Control Appeals**:
  - `GET /api/v2/admin/identity/comments/appeals.aeds` automatically excludes rows where `adverse.principal_id == admin.uuid`.
  - `POST .../appeals/{id:long}/decision.aeds` requires `ReviewCommentAppeal` Passkey Step-Up and **hard-rejects with HTTP `403`** if the reviewing administrator is the same principal who issued the adverse moderation decision. Granting an appeal restores `moderation_status = 1` and dispatches reply notices.
- **Revisions & Moderation Timeline**: `GET /api/binary/author/comments/{id:long}/revisions` (`64`/page + `Link: rel="next"`) and `GET .../moderation-timeline` (up to `128` events).
- **Root Comment PoW Policy**: `GET /api/v2/admin/identity/operations/risk-readiness/root-comment-proof.aeds` and `POST .../root-comment-proof/{step-up/begin,step-up/complete,apply}.aeds` (`ActivateRootCommentPow`, allowed TTL **`60..120 s`**).

## 4. Security & Privacy Boundaries

- All comment write/moderation endpoints enforce `verify_same_origin_mutation` and RFC 8470 `Early-Data` checks; every admin moderation/appeal/PoW-policy decision requires 45 s one-time Passkey Step-Up bound to the exact decision payload.
- Official `author`/`admin` badges are frozen at write time based on server-verified role/ownership and cannot be spoofed by client payloads or display names.
- Offline CLI fallback for emergency moderation or handle/policy adjustments lives in `fsusblog-cli comment <handle|policy|moderate>`.

## 5. Verification Entry Points

- `python3 tools/test.py e2e --filter test_03_comments_visibility` (covers public tree/context/children/thread, Scoped PoW, admin exemption & official badges, author edit/delete/appeal, single & batch moderation, dual-control appeal 403 enforcement, root PoW policy, and reports)
