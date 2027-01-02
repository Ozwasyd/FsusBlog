# WAF Shield, 8-Provider Security Challenges, and Hash-Chained Audit

> **Role**: Functional contract
> **Audience**: Security engineers, SREs, and auditors
> **Authority**: Implemented in `sql/05-v1-fusion.sql`, `src/server_domains/v1_waf_challenge_audit.cpp`, `src/http_public/http_engine.cpp`, and `web/contracts/v3-security.ts`.

## 1. Scope & Boundaries

Implements V1-Fusion edge defense-in-depth directly inside `fsusblog-server`:

- Lock-free pre-route **WAF & anti-crawler shield** (`evaluate_v1_waf_shield`) wired ahead of routing on HTTP/1.1, HTTP/2, and HTTP/3.
- **8 built-in zero-dependency security challenge providers** (including SHA-384 PoW, Argon2id Proof-of-Space, human read proof, Passkey step-ups, and pure-C++ SVG/WAV perception challenges).
- CSP violation telemetry (`/api/security/csp-report`).
- Cross-node serialized, **tamper-evident hash-chained audit logs** (`v1_audit_log`) with local JSONL spill fallback and detached signed checkpoints (`v1_audit_checkpoint`).

## 2. Prerequisites & Configuration

- Schema tables (`sql/05-v1-fusion.sql`, 8 tables): `v1_waf_rule`, `v1_waf_rule_revision`, `v1_waf_ip_list`, `v1_waf_risk_event`, `v1_waf_crawler_cidr`, `v1_security_challenge`, `v1_audit_log`, `v1_audit_checkpoint`.
- Audit spill fallback directory: `{FSUSBLOG_DATA_DIR}/audit-spill.jsonl` (default `data/audit-spill.jsonl`).
- Admin routes enforce `FSUSBLOG_ADMIN_ENABLED=1`, `admin_only_origin = true`, and strict AEDS-JSON bodies.

## 3. Behavior Contract

### 3.1 Pre-Route WAF Shield (`evaluate_v1_waf_shield`)

Backed by `WaitFreeStripedRcu<WafCompiledSnapshot>` and lock-free `StripedCounter`s (`requests_inspected`, `requests_blocked`, `requests_challenged`, `crawler_spoofs_blocked`).

- **Exempt Paths**: `/health*`, `/ready*`, `/api/binary/security/*`, `/api/binary/admin/security/*`, `/api/v2/admin/identity/*`, `/api/ops/*`, `/api/security/csp-report`.
- **Strict Evaluation Order**:
  1. **Global Read-Only Circuit Breaker** (synced from `v1_deployment_fence.read_only_mode`): rejects non-`GET`/`HEAD` requests with `503 READ_ONLY_CIRCUIT_BREAKER_ACTIVE`.
  2. **Merged Sorted IPv4 CIDR Tables (`IpCidrTable`, O(log N) binary search)**: `allow_cidrs` -> pass; `block_cidrs` -> `403 WAF_BLOCKED`; `challenge_cidrs` -> `428 SECURITY_CHALLENGE_REQUIRED`.
  3. **Search-Engine Crawler Anti-Spoofing**: Case-insensitive User-Agent containing `googlebot`, `bingbot`, or `baiduspider` passes if client IP matches `v1_waf_crawler_cidr`, else fails closed with `403 spoofed_search_crawler`. (`POST /api/binary/admin/security/anti-crawler/crawler-ranges/sync` seeds 5 canonical IPv4 CIDRs for Googlebot, Bingbot, and Applebot.)
  4. **Priority-Ordered Custom Rules (`v1_waf_rule`)**: Matches `pathPrefix`, `uaContains`, `method` -> `allow`/`log`, `challenge` (`428` + `X-Fsus-Waf-Rule`), `rate_limit` (`429` + `Retry-After: 30`), or `block` (`403` + `X-Fsus-Waf-Rule`).
- **Adaptive PoW Governor**: A 60-second sliding request window adds `+1` (`> 150`), `+2` (`> 400`), `+3` (`> 1000`), or `+4` (`> 2000`) to `base_pow_difficulty` (default `16`), clamped to `[12, max_pow_difficulty = 22]`.

### 3.2 All 8 Security Challenge Providers

Issued via `POST /api/binary/security/challenge`, verified via `.../verify`, and cancelled via `.../cancel` (5-minute challenge TTL; `pending -> verified` under `FOR UPDATE`; issues a 5-minute HMAC-signed `passToken`):

| # | Provider ID | Challenge & Verification Rule |
| --- | --- | --- |
| 1 | `pow_sha384` (accepts legacy `pow_sha256` request alias) | `SHA-384(salt:nonce)` leading zero bits `>= difficulty` (adaptive, clamped `4..24`) |
| 2 | `pospace_argon2id_v1` | RFC 9106 Argon2id (`m = 32 KiB, t = 2, p = 1, tag = 32 B`, password `salt:nonce`, salt `salt`) leading zero bits `>= min(difficulty, 12)` |
| 3 | `human_read_proof_v1` | Client telemetry proves `dwellMs >= 800 && scrollRatio >= 0.25` |
| 4 | `passkey_step_up_v1` | Requires active authenticated reader session (`optional_reader`) |
| 5 | `admin_passkey_step_up_v1` | Requires active authenticated admin session (`require_admin`) |
| 6 | `perception_localization_v2` | Pure-C++ 320×180 SVG with target blue circle at random `(tx, ty, r = 22)` (`_targetX/_targetY` stripped); verifies `(cx - tx)^2 + (cy - ty)^2 <= r^2` |
| 7 | `perception_micro_interaction_v2` | 280 px slider track with random `targetOffsetPx` in `[90, 229]`, `tolerancePx = 12`; verifies `|offsetPx - target| <= 12 && durationMs >= 120` |
| 8 | `perception_character_v3` | 5-character code (`ABCDEFGHJKLMNPQRSTUVWXYZ23456789`) rendered as pure-C++ rotated-text SVG + 8 kHz 8-bit mono PCM sine-tone WAV (`audioWavBase64`); constant-time SHA-384 verification on lowercased answer |

### 3.3 Tamper-Evident Hash-Chained Audit Log & Checkpoints

- **Ordering & Pipelining (`record_v1_audit_event`)**: Acquires cross-node PostgreSQL transaction lock `pg_advisory_xact_lock(0x46535553, 0x41554454)` (`"FSUS"`, `"AUDT"`) pipelined in 1 RTT with the current tip `entry_sha384` query (reusing an existing caller transaction when present).
- **Hash, Persistent HMAC & ML-DSA-65 Checkpoints**:
  - `canonical = "fsus:audit:v1|{stream}|{actor_id}|{actor_role}|{action}|{target_type}|{target_id}|{outcome}|{detail_json}"` (`stream IN ('security','admin','moderation','system')`)
  - `entry_sha384 = SHA-384(prev_sha384 || canonical)` (96-hex)
  - `hmac_sha384 = HMAC-SHA384(persistent_audit_hmac_key, entry_sha384)` (keyed from `FSUSBLOG_AUDIT_HMAC_KEY_HEX` or HKDF-derived from `MasterKeyring`)
- **Spill Fallback**: If PostgreSQL fails during audit append, falls back to appending JSONL under a process-local mutex to `{data_dir}/audit-spill.jsonl`.
- **Verification & Detached ML-DSA-65 Checkpoints**:
  - `GET /api/binary/author/audit` (`?stream=`), `GET .../audit/summary`, `GET .../audit/{id:long}`
  - `GET /api/binary/author/audit/{id:long}/verify`: Walks `seq 1..id`, verifying every `prev_sha384`, `entry_sha384`, and `hmac_sha384`.
  - `POST /api/binary/author/audit/checkpoint`: Persists `(seq_from, seq_to, tip_sha384, HMAC-SHA384, key_id, mldsa65_sig)` in `v1_audit_checkpoint`.

### 3.4 Admin Security Console Routes (49 Total Routes Across Domain 3)

- Public (4): `/api/binary/security/challenge{,/verify,/cancel}`, `POST /api/security/csp-report` (`204` with best-effort sampling).
- Admin Overview Aliases (8 `GET`), Options & Rollback (12 routes across `anti-crawler`, `pow`, `risk-control`, `perception-v2`), WAF Rules CRUD (4), IP Allowlist/Blocklist CRUD (6), Crawler Ranges status/sync (2), Simulation & Risk Events/Reset (8), and Hash-Chained Audit (5). Full paths are listed in [API and Routes Reference](../reference/api-and-routes.md).

### 3.5 Retention and capacity

The existing cluster tick attempts one protected transaction approximately every ten seconds. It waits up to 25 ms for a background pool slot, then applies a 25 ms lock timeout and a 200 ms statement timeout to cleanup. Each indexed pass takes up to 512 expired challenges and 512 risk events older than 168 hours, oldest first. Locked rows wait for a later tick. Both deletes roll back together on error. Delays, interruptions and backlogs can extend physical retention. Verification still checks expiry at read and at single-use update.

Admission uses separate transaction locks per table with a 50 ms lock timeout and 250 ms statement timeout. A subsequent read-committed statement includes prior committed inserts and counts existing rows after restart. It checks at most 16,384 challenges or 32,768 risk events. Challenges also share a 32 MiB scope budget. These are logical limits on new admissions. Existing databases above budget drain gradually and PostgreSQL manages physical space through vacuum. Issuance and anonymous reports return `503` at capacity. No unexpired record is evicted.

The five-minute challenge response still carries presentation assets. New rows store only the verifier inputs in `challenge_json`. The verifier accepts earlier full objects as well. Anonymous reports keep the numeric subject and a bounded reason category. The server samples at most one CSP event per process per minute and discards the body. Both event types store a redacted IP. Admin event lists return up to 100 entries and also redact IPs for these types in older rows.

Authenticated `GET /api/binary/admin/security/overview` and its aliases include process-local `retention` counters for successful automatic runs, failures, committed removals, rejected admissions, skipped CSP samples and failed CSP writes. Compare `lastSuccessMs` and `lastFailureMs` (Unix milliseconds, zero until observed) to check recovery. Counters reset on restart. Audit rows and checkpoints are outside this policy.

## 4. Security & Privacy Boundaries

- All secret challenge targets (`_targetX`, `_targetY`, expected character code) are stripped before responding to clients; perception audio and SVG assets are synthesized in pure C++ with zero external image/audio encoders.
- Audit lock ordering guarantees gap-free hash chains even under concurrent rollback or multi-worker writes; a rolled-back transaction releases the advisory lock without breaking chain continuity.
- Security console endpoints are exempt from WAF blocking so operators cannot lock themselves out during an active mitigation rule misconfiguration.

## 5. Verification Entry Points

- `python3 tools/test.py e2e --filter test_07_v1_shield_audit` (covers WAF rules, CIDR allow/block, crawler spoofing, all 8 security challenge providers, CSP reports, and hash-chained audit verification & checkpoints)
- `python3 tools/test.py pg-int --filter 'pg.audit_log*'` (verifies cross-transaction audit lock ordering, rollback integrity, and 1-slot pool audit reuse)
