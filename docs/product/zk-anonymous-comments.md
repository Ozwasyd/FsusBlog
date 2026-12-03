# Zero-Knowledge Anonymous Comments (BN254 Groth16 & RFC 9474 Blind RSA)

> **Role**: Functional contract
> **Audience**: Security engineers, cryptographers, and full-stack maintainers
> **Authority**: Implemented in `sql/05-v1-fusion.sql`, `contracts/comment_v5.circuit.json`, `src/core/v1_crypto.cpp{,m}`, `src/server_domains/v1_zk_comments_endpoints.cpp`, and `web/src/Contracts/v3-zk-comments.ts`.

## 1. Scope & Boundaries

Implements V1-Fusion unlinkable anonymous commenting using **zero-dependency pure-C++23 cryptography**:

- **RFC 9474 Blind RSA-PSS (`RSABSSA-SHA256-PSS`)** blind credential issuance for authenticated readers without storing any reader-to-credential link.
- **BN254 (`alt_bn128`) Optimal Ate Pairing Groth16** proof verification (with explicit $G_2$ subgroup check `r * B == O` on untrusted `proof.b`) or unblinded Blind RSA-PSS proof verification to mint short-lived anonymous comment tickets.
- **Credential-free anonymous submission & Ed25519 self-management** (status, edit, delete, appeal, report) that hard-rejects `Cookie` and `Authorization` headers (`400`).
- **Nullifier deduplication/blocking** and a **monotonic revocation accumulator** (`v1_anon_revocation_accumulator`).

## 2. Prerequisites & Configuration

- Schema tables (`sql/05-v1-fusion.sql`, 6 tables): `v1_anon_identity_root`, `v1_anon_credential_epoch`, `v1_anon_revocation_accumulator`, `v1_anon_nullifier`, `v1_anon_blind_issuer_key`, `v1_anon_comment_meta` (plus V2 `public.comment` and `public.v1_waf_risk_event`).
- Embedded circuit specification: `contracts/comment_v5.circuit.json` (`fsus.resources::zk_comment_v5_circuit_json()`).
- Lazily bootstraps a 1024-bit RSA blind issuer (`key_id = "blind-rsa-v1"`, `e = 65537`), epoch `1`, genesis identity root, and revocation accumulator `version = 0` on first access (`ensure_blind_issuer`). The process caches the committed issuer key and its public AEDS frame. Concurrent first reads share the persisted key, and warm public issuer reads need no database connection.

## 3. Behavior Contract

### 3.1 Circuit Specification (`contracts/comment_v5.circuit.json`)

- `schema`: `fsusblog.zk.anonymous-comment-circuit.v2`; `circuit_id`: `fsus.anonymous.comment.v5`; `public_input_layout_version`: `6`; `proof_system`: `groth16`; `curve`: `bn254`; `credential_scheme`: `rfc9474-blind-rsa-with-private-attributes`.
- **14 Public Inputs**: `action_context`, `scope`, `circuit_id`, `verifying_key_hash`, `public_input_layout_version`, `nullifier_hash`, `credential_root`, `revocation_root`, `issuer_public_key_hash`, `policy_hash`, `is_eligible`, `may_comment`, `rate_class`, `requires_moderation`.
- **8 Forbidden Public Inputs** (never exposed): `credential_epoch`, `credential_level`, `reputation_bucket`, `account_age`, `account_age_bucket`, `credential_commitment`, `credential_serial`, `member_id`.

### 3.2 End-to-End Protocol Flow (21 Routes)

```mermaid
sequenceDiagram
    participant Client as Browser (v3-zk-comments.ts)
    participant Server as fsusblog-server

    Note over Client,Server: Phase 1 — Authenticated Blind Issuance (with Session Cookie)
    Client->>Server: GET /api/binary/anonymous-credential/{root,circuit,blind-issuer}
    Client->>Client: Blind credential message (RFC 9474 RSABSSA-SHA256-PSS)
    Client->>Server: POST /api/binary/anonymous-credential/blind-issue (Reader Cookie)
    Server-->>Client: Blind signature (zero link stored between reader_id and blindedMsg)
    Client->>Client: Unblind & verify signature locally; generate Ed25519 mgmt keypair

    Note over Client,Server: Phase 2 — Credential-Free Submission (NO Cookie / NO Authorization)
    Client->>Server: POST /api/binary/comment/anonymous-ticket (Groth16 OR Blind RSA proof + nullifier)
    Server-->>Client: 3-minute HMAC-signed ticket
    Client->>Server: POST /api/binary/comment/anonymous (ticket + body + Ed25519 pubkey)
    Server-->>Client: Comment ID (nullifier atomically recorded; comment_meta stores mgmt_pubkey_hex)
```

- **Public Discovery & Revocation (6 `GET`/`POST`)**:
  - `GET /api/binary/anonymous-credential/{root,circuit,blind-issuer}`
  - `GET /api/binary/anonymous-credential/revocation/{epoch:long}/{version:long}/{revocationRoot}/full.aeds` (raw `bytea` accumulator bytes inside `EmptySuccess`, `Cache-Control: public, max-age=300, immutable`)
  - `GET /api/binary/anonymous-credential/revocation/{epoch:long}/{version:long}/{revocationRoot}/delta/{baseVersion:long}.aeds`
  - `POST /api/binary/anonymous-credential/revocation-witness` — **permanently retired**, fails closed with HTTP **`410 Gone`** (`RETIRED_REVOCATION_WITNESS_ENDPOINT`) so clients never query per-credential witnesses from the server.
- **Reader Blind Issuance (1 `POST`)**:
  - `POST /api/binary/anonymous-credential/blind-issue` (reader auth, AEDS-JSON): Signs `blindedMessageHex` with `blind_rsa_sign`, updates `v1_anon_identity_root` and increments `member_count` without recording `reader_id -> blindedMessageHex`.
- **Credential-Free Anonymous Surface (8 `POST`, AEDS-JSON, rejects `Cookie` & `Authorization` with `400`)**:
  - `POST /api/binary/comment/anonymous-ticket` (`<= 32 KiB`): Validates `scope` (`comment:v1:article:{id}:top` or `comment:v1:article:{id}:thread:*`) and `nullifier` (`32..128` chars), checks `v1_anon_nullifier` (`403` blocked, `409` duplicate), verifies either BN254 Groth16 `(proof, publicInputs)` or unblinded RFC 9474 Blind RSA-PSS `(credentialMessage, credentialSignatureHex)`, and issues a **3-minute** HMAC-SHA256 ticket `base64url(epoch|article_id|scope|nullifier|exp_ms).hmac_hex`.
  - `POST /api/binary/comment/anonymous` (`<= 32 KiB`, optional `X-Fsus-Region`): Verifies ticket HMAC/expiry, runs `screen_comment_content()`, atomically inserts `v1_anon_nullifier` (`409` on replay), inserts `public.comment` (`author_mode = 1`), links `comment_id`, and stores `mgmt_pubkey_hex` + `proof_sha256` in `v1_anon_comment_meta`.
  - `POST /api/binary/comment/{id:long}/management/{challenge,status,edit,delete,appeal}`: Uses in-memory bounded `AnonMgmtStore` (**5-minute** one-time 48-hex nonce, evicts expired above `4096`) and verifies Ed25519 signature over `"fsus:anon-mgmt:{cid}:{nonce}:{purpose_or_payload}"`. Edit resets `moderation_status = 0`; delete tombstones body; appeal requires `reason >= 10 B` and moves rejected (`2`) back to pending (`0`).
  - `POST /api/binary/comment/{id:long}/anonymous-report`: Records report in `v1_waf_risk_event` (`rule_id = 'anon_report'`, `score = 10`).
- **Admin Governance (6 Routes)**:
  - `GET /api/binary/admin/anonymous-governance/{status,nullifiers}`
  - `POST /api/binary/admin/anonymous-governance/nullifiers/block` (alias `/api/binary/author/comments/moderation/nullifiers/block`)
  - `POST /api/binary/admin/anonymous-governance/credentials/revoke` (alias `/api/binary/author/comments/moderation/anonymous-credentials/{credentialId:long}/revoke`): Under `FOR UPDATE`, appends `next_ver = prev_ver + 1` with `new_root = SHA256("rev:{prev_root}:{next_ver}:{cred_hash}")` into `v1_anon_revocation_accumulator`.

## 4. Security & Privacy Boundaries

- **Unlinkability**: Every anonymous submission/management/report route calls `reject_credentials_on_anonymous_surface(req)` first—any presence of `Cookie` or `Authorization` returns `400` fail-closed.
- **Groth16 Cryptographic Soundness**: `v1_crypto::groth16_verify` checks all curve memberships, rejects points at infinity on `(A, B, C)`, performs explicit $G_2$ subgroup verification `r * B == O` on untrusted `proof.b`, and checks the 4-pairing equation over BN254 `Fp12`.
- **No Server-Side Witness Oracle**: Retiring `/revocation-witness` (`410 Gone`) guarantees clients compute revocation non-membership locally from immutable `full.aeds` / `delta` snapshots without revealing which credential they own.

## 5. Verification Entry Points

- `python3 tools/test.py native --filter 'engines.v1_crypto_redis_js_lua'` (tests BN254 pairing, Groth16, RFC 9474 Blind RSA-PSS, BLAKE2b, Argon2id)
- `python3 tools/test.py e2e --filter test_06_v1_moderation_zk` (covers blind issuance, credential-free rejection of cookies, ticket minting, anonymous comment posting, Ed25519 management edit/delete/appeal, nullifier block, revocation accumulator, and `410 Gone` witness retirement)
