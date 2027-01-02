# Post-Quantum Anonymous Comments (ML-DSA-65 & SHA-384 Timed Mix-Pool)

> **Role**: Functional contract
> **Audience**: Security engineers, cryptographers, and full-stack maintainers
> **Authority**: Implemented in `sql/05-v1-fusion.sql`, `contracts/comment_v5.circuit.json`, `src/core/pqc.cpp{,m}`, `src/core/keystore.cpp{,m}`, `src/server_domains/v1_zk_comments_endpoints.cpp`, and `web/contracts/v3-zk-comments.ts`.

## 1. Scope & Boundaries

Implements V1-Fusion unlinkable post-quantum anonymous commenting using **zero-dependency pure-C++23 NIST PQC** (replacing classical 1024-bit Blind RSA and quantum-vulnerable BN254 Groth16):

- **ML-DSA-65 (FIPS 204) & SHA-384 Timed Mix-Pool Issuance**: Authenticated readers enqueue a SHA-384 commitment (`claim_tag_digest`) without linking it to an eventual comment. Once the batch threshold (`FSUSBLOG_ANON_MIX_MIN_BATCH`) or release window (`FSUSBLOG_ANON_MIX_WINDOW_MS`) elapses, the server injects dummy cover-traffic entries, shuffles the pool with CSPRNG, signs each credential with the `EnvelopeV3`-sealed ML-DSA-65 issuer key, atomically writes the released tickets, and permanently deletes the `user_id`-bearing mix-queue rows.
- **Burn-on-Read Credential-Free Collection & Submission**: Readers collect their signed ML-DSA-65 credential without cookies (`POST /api/binary/anonymous-credential/collect`, deleted atomically on first read) and submit comments with SHA-384 nullifiers and ML-DSA-65 self-management keys (`status`, `edit`, `delete`, `appeal`, `report`). Every anonymous surface hard-rejects `Cookie` and `Authorization` headers (`400`).
- **Nullifier Deduplication/Blocking** and a **monotonic SHA-384 revocation accumulator** (`v1_anon_revocation_accumulator`).

## 2. Prerequisites & Configuration

- Schema tables (`sql/05-v1-fusion.sql`, 8 tables): `v1_anon_identity_root`, `v1_anon_credential_epoch`, `v1_anon_revocation_accumulator`, `v1_anon_nullifier`, `v1_anon_issuer_key`, `v1_anon_mix_queue`, `v1_anon_mix_released_ticket`, `v1_anon_comment_meta` (plus V2 `public.comment` and `public.v1_waf_risk_event`).
- Embedded scheme descriptor: `contracts/comment_v5.circuit.json` (`fsus.resources::zk_comment_v5_circuit_json()`).
- Mix-pool tuning: `FSUSBLOG_ANON_MIX_MIN_BATCH` (default `8`, range `1..256`) and `FSUSBLOG_ANON_MIX_WINDOW_MS` (default `5000` ms, range `0..60000` ms).
- Lazily bootstraps an ML-DSA-65 issuer (`key_id = "pqc-mldsa65-v1"`), sealing its private key with `EnvelopeV3` (HKDF-SHA384 + RFC 8452 AES-256-GCM-SIV) under `MasterKeyring`, epoch `1`, genesis identity root, and revocation accumulator `version = 0` on first access. The process caches the committed public issuer key and its public AEDS frame.

## 3. Behavior Contract

### 3.1 Scheme Descriptor (`contracts/comment_v5.circuit.json`)

- `schema`: `fsusblog.pqc.anonymous-comment.v1`; `scheme_id`: `fsus.anonymous.mldsa65.mixed.v1`; `public_input_layout_version`: `7`; `signature_algorithm`: `FIPS 204 ML-DSA-65`; `hash_algorithm`: `FIPS 180-4 SHA-384`; `credential_issuance`: `time-window-and-batch-shuffled-mix-pool`; `management_key_algorithm`: `FIPS 204 ML-DSA-65`; `private_key_custody`: `EnvelopeV3 (HKDF-SHA384 + RFC 8452 AES-256-GCM-SIV)`.

### 3.2 End-to-End Protocol Flow (24 Route Registrations)

```mermaid
sequenceDiagram
    participant Client as Browser (v3-zk-comments.ts + pq-crypto Wasm)
    participant Server as fsusblog-server

    Note over Client,Server: Phase 1 — Authenticated Mix-Pool Request (with Session Cookie)
    Client->>Server: GET /api/binary/anonymous-credential/{root,circuit,issuer}
    Client->>Client: Generate random claimTag & claimTagDigest = SHA-384(claimTag)
    Client->>Server: POST /api/binary/anonymous-credential/request (Reader Cookie, claimTagDigest)
    Server-->>Client: Enqueued (batch released after minBatch/window with cover traffic + CSPRNG shuffle; user_id row deleted)

    Note over Client,Server: Phase 2 — Credential-Free Collect & Submit (NO Cookie / NO Authorization)
    Client->>Server: POST /api/binary/anonymous-credential/collect (claimTag; burn-on-read)
    Server-->>Client: ML-DSA-65 signed anonymous credential (deleted from v1_anon_mix_released_ticket)
    Client->>Client: Verify ML-DSA-65 issuer signature in Wasm; generate ML-DSA-65 mgmt keypair
    Client->>Server: POST /api/binary/comment/anonymous-ticket (ML-DSA-65 credential + SHA-384 nullifier)
    Server-->>Client: 3-minute HMAC-SHA384 ticket
    Client->>Server: POST /api/binary/comment/anonymous (ticket + body + ML-DSA-65 mgmt pubkey)
    Server-->>Client: Comment ID (nullifier atomically recorded; comment_meta stores ML-DSA-65 mgmt pubkey + SHA-384 proof digest)
```

- **Public Discovery & Revocation (7 routes)**:
  - `GET /api/binary/anonymous-credential/{root,circuit,issuer,blind-issuer}` (`blind-issuer` is a compatibility alias returning the active ML-DSA-65 issuer)
  - `GET /api/binary/anonymous-credential/revocation/{epoch:long}/{version:long}/{revocationRoot}/full.aeds` (raw `bytea` accumulator bytes inside `EmptySuccess`, `Cache-Control: public, max-age=300, immutable`)
  - `GET /api/binary/anonymous-credential/revocation/{epoch:long}/{version:long}/{revocationRoot}/delta/{baseVersion:long}.aeds`
  - `POST /api/binary/anonymous-credential/revocation-witness` — **permanently retired**, fails closed with HTTP **`410 Gone`** (`RETIRED_REVOCATION_WITNESS_ENDPOINT`) so clients never query per-credential witnesses from the server.
- **Reader Mix-Pool Request (2 routes)**:
  - `POST /api/binary/anonymous-credential/request` (and alias `/blind-issue`, reader auth, AEDS-JSON): Enqueues `claimTagDigest` (96-hex SHA-384) into `v1_anon_mix_queue`. When the mix batch flushes, dummy cover entries are mixed in, items are CSPRNG-shuffled, signed with ML-DSA-65, moved to `v1_anon_mix_released_ticket`, and `v1_anon_mix_queue` rows (holding `user_id`) are atomically purged.
- **Credential-Free Anonymous Surface (9 `POST`, AEDS-JSON, rejects `Cookie` & `Authorization` with `400`)**:
  - `POST /api/binary/anonymous-credential/collect`: Verifies `SHA-384(claimTag) == claim_tag_digest` and atomically deletes and returns the released ML-DSA-65 credential (`burn-on-read`).
  - `POST /api/binary/comment/anonymous-ticket` (`<= 32 KiB`): Validates `scope` (`comment:v1:article:{id}:top` or `comment:v1:article:{id}:thread:*`) and SHA-384 `nullifier` (`32..128` chars), checks `v1_anon_nullifier` (`403` blocked, `409` duplicate), verifies the ML-DSA-65 issuer signature over the credential payload, and issues a **3-minute** HMAC-SHA384 ticket `base64url(epoch|article_id|scope|nullifier|exp_ms).hmac_hex`.
  - `POST /api/binary/comment/anonymous` (`<= 32 KiB`, optional `X-Fsus-Region`): Verifies ticket HMAC-SHA384/expiry, runs `screen_comment_content()`, atomically inserts `v1_anon_nullifier` (`409` on replay), inserts `public.comment` (`author_mode = 1`), links `comment_id`, and stores the ML-DSA-65 `mgmt_pubkey_hex` + `proof_sha384` in `v1_anon_comment_meta`.
  - `POST /api/binary/comment/{id:long}/management/{challenge,status,edit,delete,appeal}`: Uses in-memory bounded `AnonMgmtStore` (**5-minute** one-time 48-hex nonce, evicts expired above `4096`) and verifies the FIPS 204 **ML-DSA-65** signature over `"fsus:anon-mgmt:{cid}:{nonce}:{purpose_or_payload}"`. Edit resets `moderation_status = 0`; delete tombstones body; appeal requires `reason >= 10 B` and moves rejected (`2`) back to pending (`0`).
  - `POST /api/binary/comment/{id:long}/anonymous-report`: Records report in `v1_waf_risk_event` (`rule_id = 'anon_report'`, `score = 10`) with a redacted IP and only a recognized reason category or `other`. The server acknowledges a report after commit and returns `503` at [capacity](waf-challenges-and-audit.md#35-retention-and-capacity).
- **Admin Governance (6 Routes)**:
  - `GET /api/binary/admin/anonymous-governance/{status,nullifiers}`
  - `POST /api/binary/admin/anonymous-governance/nullifiers/block` (alias `/api/binary/author/comments/moderation/nullifiers/block`)
  - `POST /api/binary/admin/anonymous-governance/credentials/revoke` (alias `/api/binary/author/comments/moderation/anonymous-credentials/{credentialId:long}/revoke`): Under `FOR UPDATE`, appends `next_ver = prev_ver + 1` with `new_root = SHA384("rev:{prev_root}:{next_ver}:{cred_hash}")` into `v1_anon_revocation_accumulator`.

## 4. Security & Privacy Boundaries

- **Unlinkability & Mix-Pool Erasure**: Every anonymous collection, submission, management, and report route calls `reject_credentials_on_anonymous_surface(req)` first—any presence of `Cookie` or `Authorization` returns `400` fail-closed. Mix-pool flushing injects cover traffic, CSPRNG-shuffles, deletes `user_id`-bearing queue rows atomically, and burns released tickets on first collection.
- **Quantum Resistance & Custody**: Both credential issuance and comment self-management use NIST FIPS 204 **ML-DSA-65** (NIST Level 3) with FIPS 180-4 **SHA-384** digests; the issuer private key is sealed at rest via `EnvelopeV3` (RFC 8452 AES-256-GCM-SIV) and never persisted in plaintext.
- **No Server-Side Witness Oracle**: Retiring `/revocation-witness` (`410 Gone`) guarantees clients compute revocation non-membership locally from immutable `full.aeds` / `delta` snapshots without revealing which credential they own.

## 5. Verification Entry Points

- `python3 tools/test.py native --filter 'pqc.*'` (tests FIPS 204 ML-DSA-65, EnvelopeV3, and constant-time execution)
- `python3 tools/test.py e2e --filter test_06_v1_moderation_zk` (covers ML-DSA-65 mix-pool enqueue/collect, credential-free rejection of cookies, ticket minting, anonymous comment posting, ML-DSA-65 management edit/delete/appeal, nullifier block, SHA-384 revocation accumulator, and `410 Gone` witness retirement)
