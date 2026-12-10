# Content Filter, Anti-Spam Model, and Multi-Region Legal Moderation

> **Role**: Functional contract
> **Audience**: Moderators, backend engineers, and compliance operators
> **Authority**: Implemented in `sql/05-v1-fusion.sql`, `src/base/types.cppm` (`FlatAcAutomaton`, `TcScNormalizer`), `src/server_domains/v1_moderation_filter_endpoints.cpp`, and `web/contracts/v3-moderation.ts`.

## 1. Scope & Boundaries

Provides real-time, lock-free automated comment screening and multi-region legal moderation policies applied synchronously during non-admin V2 and ZK anonymous comment submissions (`screen_comment_content()`):

- Lock-free compiled **hybrid Aho-Corasick** keyword filtering (`sensitive`, `ad`, `allow`, `custom` dictionaries) with zero-width obfuscator stripping, TC->SC normalization, and curated built-in default dictionaries (`default-sensitive`, `default-ad`) seeded automatically by `fsusblog-cli apply`.
- **HMAC-signed logistic anti-spam scoring model** with hot reload and rollback.
- **Regional legal policies** (`open`, `moderated`, `readonly`, `disabled`), policy groups/templates, global/regional runtime kill-switches, per-article overrides (`max_depth` `1..64`), and per-thread lock/slow-mode controls.

## 2. Prerequisites & Configuration

- Schema tables (`sql/05-v1-fusion.sql`, 8 tables): `v1_filter_dictionary`, `v1_filter_dictionary_version`, `v1_antispam_model`, `v1_region_policy_group`, `v1_region_policy_template`, `v1_region_legal_policy`, `v1_article_comment_policy`, `v1_thread_comment_policy`.
- Region identification on public policy queries and comment submissions uses the `X-Fsus-Region` header.
- Admin routes require `FSUSBLOG_ADMIN_ENABLED=1` and `admin_only_origin = true` (strict AEDS-JSON requests).

## 3. Behavior Contract

### 3.1 Lock-Free Normalization & DFA Aho-Corasick Engine

- **`TcScNormalizer`**: 65,536-entry BMP table folds ASCII uppercase to lowercase, maps Traditional Chinese to Simplified Chinese (`contracts/search-sc-tc-map.json`), and strips zero-width obfuscation characters (`U+200B`, `U+200C`, `U+200D`, `U+FEFF`).
- **`FlatAcAutomaton`**: Compiles dictionary entries into a compact hybrid flat-array Aho-Corasick automaton (complete 256-entry DFA jump tables on root and high-fanout nodes with `>= 8` edges, packed contiguous byte edges on low-fanout nodes), keeping 7,000+ UTF-8 terms under `~2 MiB` with zero heap allocations during scan. Collects up to `8` `sensitive` hits and `8` `ad` hits while skipping `allow` dictionary overrides.
- **Built-In Seeded Default Dictionaries**: `fsusblog-cli apply` seeds curated `default-sensitive` (`data/default-sensitive-words.txt`, `kind = 'sensitive'`) and `default-ad` (`data/default-ad-words.txt`, `kind = 'ad'`) rows into `v1_filter_dictionary` / `v1_filter_dictionary_version` (`enabled = true`, version `1`). Administrators can disable, replace, or roll them back at runtime via the moderation dictionary endpoints.
- **Wait-Free Snapshot Swap & Zero-Copy Toggle**: Published via `WaitFreeStripedRcu<CompiledFilterSnapshot>` with immutable compiled automata and anti-spam model shared through `std::shared_ptr<const CompiledFilterData>`, allowing wait-free O(1) reads across worker threads and O(1) zero-copy global runtime switch updates. The server compiles persisted dictionaries and the anti-spam model after schema admission and before binding the HTTP listener. If loading fails, startup fails closed. Comment screening and admin status requests read the compiled rules from the published snapshot.

- **Committed Rule Updates**: Dictionary and model writes serialize from transaction start through snapshot publication. The server prepares the snapshot before committing and publishes it only after PostgreSQL confirms the commit. A confirmed rollback leaves the previous snapshot in use. If the commit result cannot be confirmed, subsequent screening and moderation snapshot requests return `503` until the server restarts and reloads the persisted rules.

### 3.2 Signed Logistic Anti-Spam Model

Computes $\text{score} = \frac{1}{1 + e^{-z}}$ with defaults `bias = -2.2`, `threshold = 0.75`, `url_weight = 1.4` (up to 4 `"http"` occurrences), `repeat_char_weight = 1.6` (`>= 6` repeated characters), `upper_ratio_weight = 0.9` (`>= 16` alpha chars with `> 75%` uppercase), plus 12 built-in spam token weights or database-loaded weights authenticated with `HMAC-SHA256` (`signature_hex`).

### 3.3 Decision Pipeline (`screen_comment_content`)

Evaluated in strict priority order:
1. Global enable / emergency pause state.
2. Per-article policy (`v1_article_comment_policy`: comment enablement, `max_depth` `1..64`) and per-thread policy (`v1_thread_comment_policy`: `locked`, `slow_mode_seconds`).
3. Regional legal policy (`v1_region_legal_policy`: `open`, `moderated`, `readonly`, `disabled`).
4. Sensitive Aho-Corasick match -> hard block if `auto_block_keywords` is enabled, else pre-moderation.
5. Advertisement Aho-Corasick match or `spam_score >= threshold` -> forces pre-moderation (`moderation_status = 0`); `spam_score >= 0.96` -> hard block.

### 3.4 Endpoints (26 Routes)

- **Public (1)**: `GET /api/binary/comment/policy` (reads `X-Fsus-Region` and optional `?articleId=`).
- **Admin Runtime & Overview (4)**: `GET /api/binary/author/moderation/{overview,runtime/status}`, `POST .../runtime/{global-state,region-state}`.
- **Admin Dictionaries (5)**: `GET .../dictionaries`, `POST .../dictionaries/reload` (max `2 MiB`, supports inline upsert + hot reload), `POST .../dictionaries/{dictionaryId}/{enable,disable}`, `POST .../dictionaries/rollback`.
- **Admin Anti-Spam Model & Replay (5)**: `GET .../model/status`, `POST .../model/{reload,rollback,runtime}`, `POST .../replay/preview` (dry-run screening preview).
- **Admin Regional, Anonymous, Article & Thread Policies (11)**: `GET .../moderation/{policies,regions,region-groups,policy-templates,effective-policy/{regionCode}}`, `POST .../effective-policy/preview`, `GET|PUT .../anonymous-comment-policy`, `GET|PUT .../articles/{articleId:int}/comment-policy`, `PUT .../articles/{articleId:int}/comment-threads/{rootId:long}`.

## 4. Security & Privacy Boundaries

- Admin direct comments bypass `screen_comment_content()` only when `actor.is_admin && FSUSBLOG_ADMIN_ENABLED=1`; all ordinary reader and anonymous comments always pass through screening.
- Anti-spam model weights loaded from PostgreSQL verify `signature_hex` before activating; dictionary uploads are bounded to `2 MiB`.
- `GET /api/binary/comment/policy` is called with `credentials: 'omit'` from the frontend and exposes only effective posting rules, never internal dictionary terms or weights.

## 5. Verification Entry Points

- `python3 tools/test.py e2e --filter test_06_v1_moderation_zk` (covers public policy query, dictionary reload/enable/disable/rollback, anti-spam model scoring & replay preview, regional legal modes, and article/thread lock policies)
