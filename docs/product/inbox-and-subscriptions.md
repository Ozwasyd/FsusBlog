# Private Inbox, WebSocket Wake Streams, and Site Subscriptions

> **Role**: Functional contract
> **Audience**: Backend/frontend engineers and site operators
> **Authority**: Implemented in `sql/03-community.sql`, `src/server_domains/authoring_community_admin_endpoints.cpp`, `src/http_public/public_and_media_endpoints.cpp`, `src/server_main/server_main.cpp`, and `src/cli_worker/cli_extended_commands.cpp`.

## 1. Scope & Boundaries

Covers authenticated private user-to-admin messaging (support tickets, system reply notices, event replay, admin shared-read queue), real-time RFC 6455 WebSocket wake delivery backed by PostgreSQL `LISTEN`/`NOTIFY`, and HMAC-indexed RSS/Email site subscriptions.

- **Explicit non-goal**: FsusBlogV3 does not send outbound SMTP emails directly; subscription enrollment and cancel-proof generation establish the verifiable server-side preference ledger.

## 2. Prerequisites & Configuration

| Variable | Default | Effect |
| --- | --- | --- |
| `FSUSBLOG_PRIVATE_INBOX_WRITES` | `1` | Enables reader conversation creation and replies (`X-Fsus-Inbox-Write-Enabled`) |
| `FSUSBLOG_SUBSCRIPTION_HMAC_KEY_HEX` | unset | 32-byte hex HMAC key required for `/subscribe` and `/api/v2/subscription/{enroll,cancel}.aeds` (and `fsusblog-cli site-subscription`) |
| `FSUSBLOG_PUBLIC_ORIGIN` | unset | When `public_scheme == "https"`, `/subscribe` and subscription endpoints enforce HTTPS fail-closed |

## 3. Behavior Contract

### 3.1 Reader Inbox & Event Replay

- **Availability & PoW**: `GET /api/v2/notifications/inbox/write-availability.aeds`, `POST /api/v2/notifications/inbox/pow-create.aeds`, `POST /api/v2/notifications/inbox/{id:long}/pow-reply.aeds`.
- **Conversations & Messages**:
  - `GET /api/binary/messages/conversations` (optional HMAC cursor magic `0x4D534743` `"CSGM"` v1), `POST /api/binary/messages/conversations` (requires `X-Fsus-Client-Mutation-Id <= 64 B` + optional PoW).
  - `GET /api/binary/messages/conversations/{id:long}`, `POST .../reply`, `POST .../read`.
- **Ordered Event Replay**: `GET /api/v2/notifications/private.aeds` replays up to **`512`** ordered events (`inbox_event`) from a 54-char HMAC `X-Fsus-Inbox-Replay-Cursor` (`kind`: `12 = ConversationUpsert`, `13 = MessageAppend`, `14 = ReadUpdated`).

### 3.2 Admin Inbox Queue & System Notices

- **Queue Listing**: `GET /api/v2/admin/identity/inbox.aeds` (`24`/page; `?shared=1&status=open|pending|closed|system|unread&order=created|activity&cursor=`, 64- or 75-char HMAC cursors). Advertises `X-Fsus-Admin-Inbox-{Notice-Enabled,Shared-Read,Activity-Order,Live,Reply-Enabled,Unread}`.
- **Thread Detail & Optimistic Version**: `GET /api/v2/admin/identity/inbox/{id:long}.aeds` returns `X-Fsus-Admin-Inbox-Version` (PostgreSQL `xmin`) and `X-Fsus-Admin-Inbox-Read-Snapshot`.
- **Mutations**: `POST /api/v2/admin/identity/inbox/{id:long}/{reply-pow,reply,status-pow,status,read}.aeds`, plus system notice broadcast `POST /api/v2/admin/identity/inbox/{system-send-pow,system-send}.aeds` (idempotent via `X-Fsus-Source-Event-Id`). Offline system notice delivery is also available via `fsusblog-cli notify <ACCOUNT_UUID_OR_NAME> <SUBJECT> <BODY>`.

### 3.3 Real-Time WebSocket Wake Streams (`InboxStreamHub`)

`fsusblog-server` exposes **3** RFC 6455 WebSocket upgrade endpoints over HTTP/1.1 (subprotocol `fsus-inbox-wake.v2`):

| Endpoint | Wire Constant | Audience | Trigger |
| --- | --- | --- | --- |
| `WS /api/v2/notifications/inbox/wake` | `wire::routes::InboxStream` | Authenticated reader | PostgreSQL `NOTIFY fsus_v2_inbox` matching `account_id` |
| `WS /api/v2/admin/identity/inbox/wake` | `wire::routes::AdminInboxQueueWake` | Authenticated admin | Admin inbox queue activity (`fsus_inbox_wake` / `fsus_v2_inbox`) |
| `WS /api/v2/admin/identity/inbox/{id:long}/wake` | `wire::routes::AdminInboxWake` | Authenticated admin | Activity on thread `{id}` |

- **Wake Frame Semantics**: Wake streams never transmit message bodies over WebSocket—they broadcast zero-copy shared **20-byte `FrameType::EmptySuccess` AEDS wake frames** with **250 ms burst coalescing** driven by `BackgroundWorkers::listen_worker` (dedicated non-pooled PG connection calling `poll_notification(500)`). Clients respond to wake frames by pulling authoritative state over AEDS replay (`GET /api/v2/notifications/private.aeds` or admin inbox endpoints).
- **Per-Socket Limits**: `kMaxPendingFrames = 64`, `kMaxPendingBytes = 512 KiB`, max inbound WS payload `64 KiB`.

### 3.4 Site Subscriptions (`site_subscription`)

- **Routes**: `GET /subscribe` (`noindex, nofollow`, `Referrer-Policy: no-referrer`), `POST /api/v2/subscription/enroll.aeds`, `POST /api/v2/subscription/cancel.aeds`.
- **Rules**:
  - Rejects any query string; enforces HTTPS when `public_scheme == "https"`.
  - Channels: `1 = RSS`, `2 = Email`.
  - Email addresses are trimmed, lowercased, and indexed solely by `email_key = HMAC-SHA256(FSUSBLOG_SUBSCRIPTION_HMAC_KEY_HEX, norm_email)`.
  - Cancellation requires a single `X-Fsus-Subscription-Proof` header matching an unexpired 24-hour cancel proof issued via `fsusblog-cli site-subscription issue-cancel <EMAIL> <1|2>`.

## 4. Security & Privacy Boundaries

- WebSocket wake frames carry no private content, eliminating sensitive payload exposure in proxy frame buffers; authentication is verified during HTTP Upgrade against active `user_session`.
- Reverse proxies must route WebSocket wake paths (`/api/v2/notifications/inbox/wake` and `/api/v2/admin/identity/inbox/*`) over HTTP/1.1 with `Upgrade` / `Connection: upgrade` (RFC 8441 HTTP/2 WebSockets are not implemented).
- Subscription cancel proofs are one-time/expiring digests verified in constant time; plaintext email addresses are never exposed on public endpoints.

## 5. Verification Entry Points

- `python3 tools/test.py e2e --filter test_01_security_auth --filter test_04_media_exports` (covers reader & admin inbox conversations, PoW, replay cursor, system notices, WebSocket wake upgrade & `NOTIFY` delivery, and subscription enroll/CLI cancel-proof/cancel)
