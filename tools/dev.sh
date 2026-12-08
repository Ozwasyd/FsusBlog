#!/usr/bin/env bash
set -euo pipefail

repo="$(cd "$(dirname "$0")/.." && pwd -P)"
cd "$repo"

if [[ -n "${PG_BIN:-}" ]]; then
  export PATH="$PG_BIN:$PATH"
fi
export PATH="/opt/homebrew/opt/postgresql@18/bin:/usr/local/opt/postgresql@18/bin:/usr/lib/postgresql/18/bin:$PATH"
export LC_ALL=C

usage() {
  cat <<'EOF'
Usage: ./tools/dev.sh [options]

Starts an isolated local FsusBlogV3 development/demo stack with frontend HMR:
  - Persistent PostgreSQL 18 cluster in .dev-data/pgdata (port 55432 by default)
  - Native C++23 fsusblog-server (http://127.0.0.1:5080 by default)
  - Vite HMR dev server consuming @ozwasyd/fsusui (unified single-origin http://localhost:5173)

Options:
  --reset          Wipe .dev-data/ and initialize a fresh database before starting
  --seed           Idempotently seed demo articles, taxonomy, comments, read counts,
                   traffic stats, ML-DSA-65 signed appearance themes, publication
                   transparency key, site pages, and an inbox thread
  --admin-session  Provision a local dev Passkey fixture + 24h admin cookie in .dev-data/
  --db-only        Start only PostgreSQL + initialized schema/data dir (for native debugging)
  --no-build       Skip automatic incremental C++23 rebuild check (requires prebuilt build/bin/)
  -h, --help       Show this help message

Environment overrides:
  FSUS_DEV_PG_PORT     PostgreSQL port (default: 55432)
  FSUS_DEV_API_PORT    Backend fsusblog-server port (default: 5080)
  FSUS_DEV_WEB_PORT    Vite dev server port (default: 5173)
  PG_BIN               PostgreSQL 18 bin/ directory override
EOF
}

reset_db=0
seed_demo=0
dev_admin_session=0
db_only=0
no_build=0

while (($# > 0)); do
  case "$1" in
    --reset) reset_db=1 ;;
    --seed) seed_demo=1 ;;
    --admin-session) dev_admin_session=1 ;;
    --db-only) db_only=1 ;;
    --no-build) no_build=1 ;;
    -h|--help) usage; exit 0 ;;
    *) printf 'Unknown option: %s\n' "$1" >&2; usage >&2; exit 2 ;;
  esac
  shift
done

pg_port="${FSUS_DEV_PG_PORT:-55432}"
api_port="${FSUS_DEV_API_PORT:-5080}"
web_port="${FSUS_DEV_WEB_PORT:-5173}"
dev_root="$repo/.dev-data"
pg_data="$dev_root/pgdata"
pg_sock="$dev_root/pgsock"
site_data="$dev_root/site-data"
secrets_file="$dev_root/secrets.env"
appearance_trust_env="$dev_root/appearance-trust.env"
signing_env="$dev_root/signing.env"
db_name="fsusblog_v3_dev"

required_tools=(python3 initdb pg_ctl createdb psql openssl)
(( db_only )) || required_tools+=(curl pnpm)
for cmd in "${required_tools[@]}"; do
  if ! command -v "$cmd" >/dev/null 2>&1; then
    printf 'Missing required tool: %s\n' "$cmd" >&2
    exit 1
  fi
done

started_pg=0
server_pid=""
web_pid=""

stop_pg() {
  pg_ctl -D "$pg_data" -m fast stop >/dev/null 2>&1 || true
}

write_secret() {
  umask 077
  cat > "$1"
  chmod 600 "$1"
}

json_field() {
  python3 -c 'import json, sys; print(json.loads(sys.stdin.read())[sys.argv[1]])' "$1"
}

cleanup() {
  local code=$? pid
  trap - EXIT INT TERM
  for pid in "$web_pid" "$server_pid"; do
    if [[ -n "$pid" ]]; then
      kill "$pid" 2>/dev/null || true
      wait "$pid" 2>/dev/null || true
    fi
  done
  if (( started_pg )); then stop_pg; fi
  exit "$code"
}
trap cleanup EXIT INT TERM

if (( reset_db )); then
  if [[ -f "$pg_data/postmaster.pid" ]]; then stop_pg; fi
  chmod -R u+w -- "$dev_root" 2>/dev/null || true
  rm -rf -- "$dev_root"
fi

mkdir -p "$dev_root" "$pg_sock" "$site_data" "$site_data/checkpoints"
chmod 700 "$dev_root" "$site_data"

# Ensure baseline static site-pages exist so /about, /privacy, /guidelines, /copyright and the editor work out-of-the-box.
site_pages_dir="$site_data/site-pages"
if [[ ! -d "$site_pages_dir" ]]; then
  mkdir -p "$site_pages_dir"
  while IFS='|' read -r slug heading body; do
    printf '# %s\n\n%s\n' "$heading" "$body" > "$site_pages_dir/$slug.md"
  done <<'EOF'
about|About|Local FsusBlogV3 development instance.
privacy|Privacy|Local development privacy placeholder.
guidelines|Guidelines|Local development community guidelines placeholder.
copyright|Copyright|Local development copyright notice placeholder.
EOF
fi

# Ensure native C++23 production binaries exist and are up to date (preserving existing LTO/no-LTO build flags).
cli_bin="$repo/build/bin/fsusblog-cli"
server_bin="$repo/build/bin/fsusblog-server"
worker_bin="$repo/build/bin/fsusblog-plugin-worker"

if (( no_build )); then
  for bin in "$cli_bin" "$server_bin" "$worker_bin"; do
    if [[ ! -x "$bin" ]]; then
      printf 'Missing prebuilt binary with --no-build: %s\n' "$bin" >&2
      exit 1
    fi
  done
else
  stale_bins=$(python3 - "$repo" <<'PY'
import pathlib, sys
repo = pathlib.Path(sys.argv[1])
bins = [repo / "build" / "bin" / n for n in ("fsusblog-cli", "fsusblog-server", "fsusblog-plugin-worker")]
newest = 0.0
for root_name in ("src", "sql", "contracts"):
    root = repo / root_name
    if not root.exists():
        continue
    for p in root.rglob("*"):
        if p.is_file() and p.suffix in {".cpp", ".cppm", ".S", ".sql", ".json"}:
            newest = max(newest, p.stat().st_mtime)
stale = [b.name for b in bins if not b.exists() or b.stat().st_mtime < newest]
print(" ".join(stale))
PY
)
  if [[ -n "$stale_bins" ]]; then
    build_args=(--targets prod)
    if [[ ! -f "$repo/build/flags.stamp" ]] || ! grep -q -- '-flto=thin' "$repo/build/flags.stamp"; then
      build_args+=(--no-lto)
    fi
    printf '[dev] Building C++23 production binaries (%s)...\n' "$stale_bins"
    python3 "$repo/tools/build.py" "${build_args[@]}"
  fi
fi

# Persist local development secrets across restarts (Master KEK, Audit HMAC, TOTP, Recovery Pepper, Subscription HMAC).
if [[ ! -f "$secrets_file" ]]; then
  "$cli_bin" init-secrets | write_secret "$secrets_file"
fi
set -a
# shellcheck disable=SC1090
source "$secrets_file"
set +a

# Seed real FIPS 204 ML-DSA-65 signed local demo appearance packages (.fstheme) when --seed is enabled
# so /admin/site appearance switching works out-of-the-box against pinned ML-DSA-65 trust keys.
appearance_dir="$site_data/appearance"
extensions_dir="$site_data/extensions"
export FSUSBLOG_EXTENSIONS_DIR="$extensions_dir"
if (( seed_demo )) && { [[ ! -f "$appearance_dir/editorial-moss.fstheme" ]] || [[ ! -f "$appearance_dir/warm-terracotta.fstheme" ]] || [[ ! -f "$appearance_trust_env" ]]; }; then
  printf '[dev] Provisioning ML-DSA-65 signed demo appearance packages in %s...\n' "$appearance_dir"
  mkdir -p "$appearance_dir" "$extensions_dir"
  chmod 700 "$appearance_dir" "$extensions_dir"
  appearance_key="$dev_root/appearance-publisher.key"
  if [[ ! -f "$appearance_key" ]]; then
    pub_b64=$("$cli_bin" keystore mldsa65-keygen "$appearance_key" | json_field publicKeyB64)
  else
    pub_b64=$("$cli_bin" keystore mldsa65-sign "$appearance_key" --ctx fsus:appearance:v3 --msg-hex 00 | json_field publicKeyB64)
  fi
  "$cli_bin" extension init >/dev/null
  if ! grep -q '"dev-appearance-1"' "$extensions_dir/registry.json" 2>/dev/null; then
    "$cli_bin" extension trust dev-appearance-1 "$pub_b64" >/dev/null
  fi
  python3 - "$cli_bin" "$appearance_key" "$appearance_dir" "$appearance_trust_env" "$pub_b64" <<'PY'
import base64, json, os, pathlib, shlex, subprocess, sys, zipfile

cli_bin, key_file, out_dir, trust_env, pub_b64 = sys.argv[1:6]
out_root = pathlib.Path(out_dir)

themes = [
    (
        "editorial-moss",
        "dev.editorial-moss",
        "1.0.0",
        "Editorial Moss",
        "#225533", "#1b4429", "#8ce0a8", "#b3edd0",
    ),
    (
        "warm-terracotta",
        "dev.warm-terracotta",
        "1.0.0",
        "Warm Terracotta",
        "#7c2d12", "#66240e", "#f5b895", "#fad0b6",
    ),
]

for slug, pkg_id, version, name, light_a, light_h, dark_a, dark_h in themes:
    manifest_bytes = json.dumps(
        {
            "id": pkg_id,
            "version": version,
            "name": name,
            "kind": "theme",
            "publisher": "dev.local",
        },
        separators=(",", ":"),
        ensure_ascii=True,
    ).encode("utf-8")
    css_bytes = (
        f"html:root:not(.dark){{--fsus-color-action-primary:{light_a};--fsus-color-action-primary-hover:{light_h}}}\n"
        f"html:root.dark{{--fsus-color-action-primary:{dark_a};--fsus-color-action-primary-hover:{dark_h}}}\n"
        f"@media(prefers-color-scheme:dark){{html:root:not(.light):not(.dark){{--fsus-color-action-primary:{dark_a};--fsus-color-action-primary-hover:{dark_h}}}}}\n"
    ).encode("utf-8")
    res = subprocess.run(
        [cli_bin, "keystore", "mldsa65-sign", key_file, "--ctx", "fsus:appearance:v3", "--msg-hex", manifest_bytes.hex()],
        check=True,
        capture_output=True,
        text=True,
    )
    sig_b64 = json.loads(res.stdout)["signatureB64"]
    sig_bytes = base64.urlsafe_b64decode(sig_b64 + "=" * (-len(sig_b64) % 4))

    target = out_root / f"{slug}.fstheme"
    if target.exists():
        target.chmod(0o600)
    with zipfile.ZipFile(target, "w", compression=zipfile.ZIP_DEFLATED) as zf:
        zf.writestr("manifest.json", manifest_bytes)
        zf.writestr("theme.css", css_bytes)
        zf.writestr("signature.mldsa65", sig_bytes)
    target.chmod(0o400)

trust_path = pathlib.Path(trust_env)
trust_path.write_text(
    f"FSUSBLOG_APPEARANCE_TRUST_KEYS={shlex.quote('dev-appearance-1:' + pub_b64)}\n",
    encoding="utf-8",
)
os.chmod(trust_path, 0o600)
PY
fi

# Seed an RFC 5737 / RFC 3849 documentation-only offline IPv4 + IPv6 traffic region CSV map when --seed is enabled
# so /admin/site and /admin/analytics render realistic region rankings on local loopback dev without matching public IPs.
traffic_regions_file="$site_data/traffic-regions.csv"
if (( seed_demo )) && [[ ! -f "$traffic_regions_file" ]]; then
  printf '[dev] Provisioning demo offline traffic region map (IPv4 + IPv6) in %s...\n' "$traffic_regions_file"
  cat > "$traffic_regions_file" <<'CSV'
# RFC 5737 / RFC 3849 documentation-only IPv4 & IPv6 CIDRs for local loopback demo
192.0.2.0/24,CN-SH
198.51.100.0/24,CN-BJ
203.0.113.0/24,US
2001:db8:1::/48,JP
2001:db8:2::/48,CN-GD
CSV
  chmod 600 "$traffic_regions_file"
fi

# Start or reuse persistent local PG 18 cluster.
if [[ ! -d "$pg_data/base" ]]; then
  printf '[dev] Initializing PostgreSQL 18 cluster in %s...\n' "$pg_data"
  initdb -D "$pg_data" -U postgres --auth=trust --encoding=UTF8 --locale=C >/dev/null
fi

if ! pg_ctl -D "$pg_data" status >/dev/null 2>&1; then
  printf '[dev] Starting PostgreSQL 18 on 127.0.0.1:%s...\n' "$pg_port"
  pg_ctl -D "$pg_data" -l "$dev_root/postgres.log" \
    -o "-p $pg_port -k $pg_sock -h 127.0.0.1" start >/dev/null
  started_pg=1
else
  printf '[dev] Reusing running PostgreSQL cluster in %s.\n' "$pg_data"
fi

export FSUSBLOG_PG_SSLMODE="disable"
export FSUSBLOG_DB="Host=127.0.0.1;Port=$pg_port;Username=postgres;Database=$db_name;SslMode=disable"
psql_base=(psql -X -q --no-password -h 127.0.0.1 -p "$pg_port" -U postgres -v ON_ERROR_STOP=1)
psql_db=("${psql_base[@]}" -d "$db_name")

db_exists=$("${psql_base[@]}" -At -d postgres -c "SELECT 1 FROM pg_database WHERE datname = '$db_name'")
reused_dev_data=0
if [[ "$db_exists" != "1" ]]; then
  createdb -h 127.0.0.1 -p "$pg_port" -U postgres -T template0 "$db_name"
  printf '[dev] Applying FsusBlogV3 schema (01..05) via fsusblog-cli...\n'
  "$cli_bin" plan "$dev_root/plan.json"
  "$cli_bin" apply "$dev_root/plan.json" >/dev/null
else
  reused_dev_data=1
fi

if ! "$cli_bin" verify >/dev/null 2>&1; then
  printf '[dev] Existing .dev-data/ database failed schema verification (schema likely changed).\n' >&2
  printf '[dev] Your local data was NOT modified. Run '\''./tools/dev.sh --reset --seed'\'' to rebuild a fresh dev database.\n' >&2
  exit 1
fi

admin_bootstrap_key=""
admin_passkey_enrolled=0
reader_login_ticket=""
reader_passkey_enrolled=0
dev_admin_cookie=""

db_empty() {
  [[ "$("${psql_db[@]}" -Atc "SELECT count(*) FROM $1")" == "0" ]]
}

user_has_passkey() {
  ! db_empty "public.passkey_credential c JOIN public.blog_user u ON u.id = c.user_id WHERE u.name = '$1'"
}

ensure_dev_admin() {
  if db_empty "public.blog_user WHERE name = 'dev-admin' AND role = 'admin'"; then
    admin_bootstrap_key=$("$cli_bin" admin-identity bootstrap dev-admin | json_field bootstrapToken)
  elif user_has_passkey "dev-admin"; then
    admin_passkey_enrolled=1
  elif (( ! dev_admin_session )); then
    # dev-admin exists without any enrolled Passkey yet; refresh its 10m bootstrap token non-destructively.
    admin_bootstrap_key=$("$cli_bin" admin-identity bootstrap dev-admin | json_field bootstrapToken)
  fi
}

refresh_existing_dev_identities() {
  if ! db_empty "public.blog_user WHERE name = 'dev-admin' AND role = 'admin'"; then
    if user_has_passkey "dev-admin"; then
      admin_passkey_enrolled=1
    elif (( ! dev_admin_session )) && [[ -z "$admin_bootstrap_key" ]]; then
      admin_bootstrap_key=$("$cli_bin" admin-identity bootstrap dev-admin | json_field bootstrapToken)
    fi
  fi
  if ! db_empty "public.blog_user WHERE name = 'dev-reader'"; then
    if user_has_passkey "dev-reader"; then
      reader_passkey_enrolled=1
    elif [[ -z "$reader_login_ticket" ]]; then
      reader_login_ticket=$("$cli_bin" ticket dev-reader | json_field ticket)
    fi
  fi
}

apply_seed_sql() {
  "${psql_db[@]}" >/dev/null
  "$cli_bin" verify >/dev/null
}

if (( seed_demo )); then
  printf '[dev] Ensuring demo seed data...\n'
  ensure_dev_admin

  # Provision native FIPS 204 ML-DSA-65 + FIPS 205 SLH-DSA-192s publication transparency keys.
  pub_signing_key="$dev_root/publication-signing.key"
  if [[ ! -f "$signing_env" ]] || [[ ! -f "$pub_signing_key" ]]; then
    printf '[dev] Provisioning ML-DSA-65 publication transparency key...\n'
    tr_json=$("$cli_bin" publication-transparency enable dev-key-v1 --key-out "$pub_signing_key")
    python3 - "$signing_env" "$pub_signing_key" "$tr_json" <<'PY'
import json, os, pathlib, shlex, sys

env_path, key_path, raw = sys.argv[1:4]
doc = json.loads(raw)
lines = [
    f"FSUSBLOG_SIGNING_KEY_ID={shlex.quote(doc['keyId'])}",
    f"FSUSBLOG_SIGNING_KEY_PATH={shlex.quote(key_path)}",
    f"FSUSBLOG_SLH_SIGNING_KEY_PATH={shlex.quote(key_path + '.slh')}",
    f"FSUSBLOG_INTEGRITY_KEYS_JSON={shlex.quote(doc['integrityKeysJson'])}",
]
p = pathlib.Path(env_path)
p.write_text("\n".join(lines) + "\n", encoding="utf-8")
os.chmod(p, 0o600)
PY
  fi

  if db_empty "public.blog_user WHERE name = 'dev-reader'"; then
    reader_login_ticket=$("$cli_bin" operator --reader dev-reader | json_field ticket)
    "$cli_bin" comment handle dev-reader "Dev Reader" >/dev/null
  elif user_has_passkey "dev-reader"; then
    reader_passkey_enrolled=1
  else
    reader_login_ticket=$("$cli_bin" ticket dev-reader | json_field ticket)
  fi

  if db_empty "public.article"; then
    # Feed publications and the unpublished draft to the same transaction in their original identity order.
    write_demo_article() {
      local ordinal=$1 age=$2 summary=${3:-} category=${4:-} tags=${5:-}
      local article="a$ordinal" revision="r$ordinal" command="c$ordinal" publication="p$ordinal"
      local pub_rev="NULL" pub_count="0" is_pub="false" summary_sql="NULL"
      if [[ -n "$summary" ]]; then
        pub_rev="1" pub_count="1" is_pub="true" summary_sql="'$summary'"
      fi
      cat <<SQL
WITH owner AS (
  SELECT id FROM public.blog_user WHERE name = 'dev-admin' AND role = 'admin'
),
$article AS (
  INSERT INTO public.article (owner_id, revision, title, body, published_revision, publication_count, deleted, created_at, updated_at)
  SELECT id, 1,
SQL
      cat
      cat <<SQL
         $pub_rev, $pub_count, false, now() - interval '$age', now() - interval '$age'
  FROM owner RETURNING id, owner_id, title, body, created_at
),
$revision AS (
  INSERT INTO public.article_revision (article_id, revision, title, body, happened_at, author_summary)
  SELECT id, 1, title, body, created_at, $summary_sql FROM $article
  RETURNING article_id, revision, happened_at
),
$command AS (
  INSERT INTO public.article_command (actor_id, command_id, fingerprint, article_id, revision, title, body, published)
  SELECT $article.owner_id, gen_random_uuid(), pg_catalog.sha384(convert_to('seed-$article-r1', 'UTF8')), $article.id, 1, $article.title, $article.body, $is_pub FROM $article
  RETURNING actor_id, command_id, article_id, revision
)
SQL
      if [[ -n "$summary" ]]; then
        cat <<SQL
,
$publication AS (
  INSERT INTO public.article_publication (article_id, revision, publication_no, published_at)
  SELECT article_id, revision, 1, happened_at FROM $revision
  RETURNING article_id, publication_id, revision, publication_no, published_at
),
h$ordinal AS (
  INSERT INTO public.article_publication_history (article_id, event_no, revision, publication_no, publication_id, kind, reason, happened_at, actor_id, command_id)
  SELECT $publication.article_id, 1, $publication.revision, $publication.publication_no, $publication.publication_id, 'publish', 'author-published', $publication.published_at, $command.actor_id, $command.command_id
  FROM $publication JOIN $command ON $command.article_id = $publication.article_id
),
o$ordinal AS (
  INSERT INTO public.blog_outbox (article_id, revision, kind, created_at, processed_at)
  SELECT article_id, revision, 'publish', published_at, published_at FROM $publication
),
rr$ordinal AS (
  INSERT INTO public.article_revision_rights (article_id, revision, enabled, license_type, copyright_holder, copyright_year, rights_statement, attribution_template, copy_policy, max_excerpt_chars, allow_code_copy, show_public_badge, proof_binding_enabled)
  SELECT article_id, revision, true, 'CC-BY-4.0', 'FsusBlogV3 Dev', 2026, 'Licensed under CC-BY-4.0.', '{title}', 'append-attribution', 300, true, true, false FROM $revision
),
pr$ordinal AS (
  INSERT INTO public.article_publication_rights (article_id, publication_id, revision)
  SELECT article_id, publication_id, revision FROM $publication
),
cat$ordinal AS (
  INSERT INTO public.article_revision_category (article_id, revision, category_id)
  SELECT $revision.article_id, $revision.revision, cat.id FROM $revision, public.category cat WHERE cat.name = '$category'
),
tag$ordinal AS (
  INSERT INTO public.article_revision_tag (article_id, revision, tag_id)
  SELECT $revision.article_id, $revision.revision, t.id FROM $revision, public.tag t WHERE t.name IN ($tags)
),
cw$ordinal AS (
  INSERT INTO public.comment_public_write (article_id) SELECT id FROM $article
)
SQL
      fi
      printf 'SELECT 1;\n\n'
    }

    {
      cat <<'SQL'
BEGIN;

INSERT INTO public.category (name, description) VALUES
  ('Engineering', 'Zero-dependency C++23 modules, PQC cryptography, binary protocols, and systems engineering.'),
  ('Essays', 'Notes on writing, minimalism, and web craftsmanship.');

INSERT INTO public.tag (name, description) VALUES
  ('cpp23', 'Pure C++23 Named Modules native engine'),
  ('postgresql', 'PostgreSQL 18 native v3 wire protocol and storage'),
  ('vue', 'Vue 3.5 and FsusUI 2.0 workspace'),
  ('aeds', 'AEDS v2 binary framing'),
  ('pqc', 'NIST FIPS 203/204/205 post-quantum cryptography');

INSERT INTO public.tag_url_name (name_key, tag_id)
SELECT lower(name), id FROM public.tag;

SQL
      write_demo_article 1 '3 days' \
        '介绍 FsusBlogV3 纯 C++23 模块化原生架构、后量子签名、Vite HMR 联动 FsusUI 与 AEDS 帧调试方式。' \
        Engineering "'cpp23', 'postgresql', 'aeds', 'pqc'" <<'ARTICLE'
         'FsusBlogV3 本地开发与 AEDS 二进制协议导览',
         E'## 欢迎使用 FsusBlogV3\n\n这是一篇用于本地热重载与全栈演示的示例文章。\n\n- 后端运行在零外部依赖的 **C++23 Named Modules**（`fsusblog-server`）+ **PostgreSQL 18** 原生线协议引擎之上\n- 内置 **NIST FIPS 203/204/205** 后量子密码学（ML-KEM-768、ML-DSA-65、SLH-DSA-192s）与全链路 PQ-TLS / HTTP/2 / HTTP/3\n- 前端通过 Vite HMR 消费 `@ozwasyd/fsusui@2.0.1-preview.2` 组件、原生 Markdown Wasm 与独立 `wasm32` PQC 核\n- 全部运行时业务接口统一采用 `AEDS v2` 二进制帧\n\n```ts\n// 在浏览器控制台开启 AEDS 二进制帧调试日志\nwindow.__fsusDebug?.aeds(true)\n```\n',
ARTICLE
      write_demo_article 2 '1 day' \
        'Notes on reading typography, FsusUI token discipline, and live local iteration.' \
        Essays "'vue'" <<'ARTICLE'
         'Designing for Quiet Restraint in Reading Interfaces',
         E'## Intellectual Minimalism\n\nGood editorial software stays out of the reader''s way. Clear hierarchy, crisp spacing, and deterministic interactions matter more than ornamental chrome.\n\n### Local Live Editing\n\nEdit any file under `web/src/` and watch Vite HMR update the page instantaneously.\n',
ARTICLE
      # Seed one unpublished draft visible inside /admin/articles.
      write_demo_article 3 '2 hours' <<'ARTICLE'
         '未发布草稿：编辑器与 Canvas 调试沙箱',
         E'这是一篇尚未发布的草稿，可在管理后台 `/admin/articles` 中直接编辑或发布。\n',
ARTICLE
      cat <<'SQL'

-- Seed one approved public comment and one pending comment for /admin/interaction moderation queue.
WITH first_article AS (
  SELECT id FROM public.article WHERE published_revision IS NOT NULL ORDER BY id ASC LIMIT 1
),
reader AS (
  SELECT id FROM public.blog_user WHERE name = 'dev-reader'
),
seed_comments(id, status, body, age, mod_ver, tag) AS (
  VALUES
    (1::bigint, 1, '本地开发环境跑起来非常丝滑，C++23 原生引擎响应很快，AEDS 帧调试也清楚多了。', interval '6 hours', 2, 'seed-c1'),
    (2::bigint, 0, '这是一条待审核测试评论，可在后台 Interaction -> Moderation queue 中体验审核流程。', interval '30 minutes', 1, 'seed-c2')
),
inserted AS (
  INSERT INTO public.comment (article_id, id, parent_id, root_id, parent_depth, reply_to_id, depth, moderation_status, deleted, body, author_mode, display_name, display_language, created_at, moderation_version)
  SELECT first_article.id, s.id, NULL, s.id, NULL, NULL, 0, s.status, false, s.body, 3, 'Dev Reader', 'zh-CN', now() - s.age, s.mod_ver
  FROM first_article CROSS JOIN seed_comments s
  RETURNING article_id, id
),
cmds AS (
  INSERT INTO public.comment_submit_command (user_id, command_id, fingerprint, article_id, comment_id)
  SELECT reader.id, gen_random_uuid(), pg_catalog.sha384(convert_to(s.tag, 'UTF8')), i.article_id, i.id
  FROM reader CROSS JOIN inserted i JOIN seed_comments s ON s.id = i.id
)
INSERT INTO public.comment_account_owner (article_id, comment_id, user_id)
SELECT i.article_id, i.id, reader.id FROM inserted i CROSS JOIN reader;

SELECT setval(pg_get_serial_sequence('public.comment', 'id'), (SELECT COALESCE(max(id), 1) FROM public.comment));

-- Seed one reader support inbox thread visible in /user/messagebox and /admin/interaction.
WITH reader AS (
  SELECT id FROM public.blog_user WHERE name = 'dev-reader'
),
conv AS (
  INSERT INTO public.inbox_conversation (account_id, subject, status, is_system, last_message_at)
  SELECT id, '本地联调测试工单', 0, false, now() - interval '20 minutes' FROM reader
  RETURNING id, account_id, last_message_at
),
msg AS (
  INSERT INTO public.inbox_message (conversation_id, sender, is_internal, body, sent_at)
  SELECT id, 0, false, '你好，这是一条用于验证站内信与后台支持收件箱实时联调的示例消息。', last_message_at FROM conv
  RETURNING conversation_id, id, sent_at
),
deliv AS (
  INSERT INTO public.inbox_delivery (account_id, last_sequence)
  SELECT account_id, 1 FROM conv
  ON CONFLICT (account_id) DO UPDATE SET last_sequence = public.inbox_delivery.last_sequence + 1
  RETURNING account_id, last_sequence
)
INSERT INTO public.inbox_event (account_id, sequence, kind, conversation_id, message_id, occurred_at)
SELECT deliv.account_id, deliv.last_sequence, 12, msg.conversation_id, msg.id, msg.sent_at
FROM deliv, msg;

UPDATE public.inbox_conversation c
SET last_message_id = (SELECT max(m.id) FROM public.inbox_message m WHERE m.conversation_id = c.id)
WHERE c.last_message_id IS NULL;

COMMIT;
SQL
    } | apply_seed_sql
  fi

  if db_empty "public.article_read_total"; then
    apply_seed_sql <<'SQL'
BEGIN;

-- Seed consistent verified read counts for the first two published articles so the homepage
-- "Popular articles" section displays realistic demo counts on local HTTP dev.
WITH ranked AS (
  SELECT id, row_number() OVER (ORDER BY id ASC) AS seq
  FROM public.article
  WHERE published_revision IS NOT NULL AND NOT deleted
),
seeded_totals AS (
  INSERT INTO public.article_read_total (article_id, views)
  SELECT id, CASE seq WHEN 1 THEN 128 WHEN 2 THEN 74 END
  FROM ranked
  WHERE seq <= 2
  ON CONFLICT (article_id) DO NOTHING
  RETURNING article_id
),
seeded_hours AS (
  INSERT INTO public.article_read_hour (article_id, hour_utc, count)
  SELECT r.id, date_trunc('hour', now(), 'UTC') - make_interval(hours => v.hours_ago), v.cnt
  FROM ranked r
  JOIN (VALUES
    (1, 26, 21::bigint), (1, 18, 34::bigint), (1,  8, 45::bigint), (1,  2, 28::bigint),
    (2, 20, 19::bigint), (2, 10, 24::bigint), (2,  3, 31::bigint)
  ) AS v(seq, hours_ago, cnt) ON v.seq = r.seq
  WHERE EXISTS (SELECT 1 FROM seeded_totals st WHERE st.article_id = r.id)
  ON CONFLICT (article_id, hour_utc) DO NOTHING
),
seeded_dwell AS (
  INSERT INTO public.article_read_dwell (article_id, day_utc, bucket, count)
  SELECT r.id, ((now() AT TIME ZONE 'UTC')::date - v.days_ago), v.bucket, v.cnt
  FROM ranked r
  JOIN (VALUES
    (1, 1, 0,  9::bigint), (1, 1, 1, 18::bigint), (1, 1, 2, 19::bigint), (1, 1, 3,  9::bigint),
    (1, 0, 0, 11::bigint), (1, 0, 1, 22::bigint), (1, 0, 2, 26::bigint), (1, 0, 3, 14::bigint),
    (2, 1, 0,  4::bigint), (2, 1, 1,  7::bigint), (2, 1, 2,  5::bigint), (2, 1, 3,  3::bigint),
    (2, 0, 0,  9::bigint), (2, 0, 1, 18::bigint), (2, 0, 2, 17::bigint), (2, 0, 3, 11::bigint)
  ) AS v(seq, days_ago, bucket, cnt) ON v.seq = r.seq
  WHERE EXISTS (SELECT 1 FROM seeded_totals st WHERE st.article_id = r.id)
  ON CONFLICT (article_id, day_utc, bucket) DO NOTHING
)
UPDATE public.article_read_epoch
SET last_epoch = GREATEST(COALESCE(last_epoch, 0), floor(extract(epoch FROM (now() - interval '1 hour')) / 900)::bigint)
WHERE singleton AND EXISTS (SELECT 1 FROM seeded_totals);

COMMIT;
SQL
  fi

  if db_empty "public.site_traffic_daily_summary WHERE day >= (now() AT TIME ZONE 'UTC')::date - 29"; then
    python3 - <<'PY' | apply_seed_sql
import datetime, hashlib, math, struct

def make_hll_hex(seed_tag: str, count: int) -> str:
    regs = bytearray(4096)
    for i in range(max(0, count)):
        digest = hashlib.sha256(f"{seed_tag}:{i}".encode("utf-8")).digest()
        h = struct.unpack_from("<Q", digest, 0)[0]
        idx = h >> 52
        w = (h << 12) & ((1 << 64) - 1)
        if w == 0:
            rho = 53
        else:
            rho = (64 - w.bit_length()) + 1
        if rho > regs[idx]:
            regs[idx] = rho
    return regs.hex()

now_utc = datetime.datetime.now(datetime.timezone.utc).replace(minute=0, second=0, microsecond=0)
today = now_utc.date()

print("BEGIN;")

# 1. Seed 120 days of daily traffic summaries (human + bot), regions, paths, referrers, and clients
#    so 7d / 30d / 90d trends, period-over-period deltas, HLL UV, and breakdowns work out of the box.
for days_ago in range(119, -1, -1):
    day = today - datetime.timedelta(days=days_ago)
    day_s = day.isoformat()
    # Smooth upward trend with weekly wave so recent 30d shows realistic growth over previous 30d
    growth = 1.0 + (119 - days_ago) * 0.0045
    wave = 1.0 + 0.22 * math.sin(days_ago * 0.9) + 0.1 * math.cos(days_ago * 0.35)
    human_pv = max(24, int(round(68 * growth * wave)))
    human_uv = max(12, int(round(human_pv * 0.54)))
    bot_pv = max(6, int(round(18 * growth * (0.9 + 0.15 * math.cos(days_ago * 0.7)))))
    bot_uv = max(3, int(round(bot_pv * 0.35)))

    h_hll = make_hll_hex(f"day-h-{day_s}", human_uv)
    b_hll = make_hll_hex(f"day-b-{day_s}", bot_uv)
    print(f"INSERT INTO public.site_traffic_daily_summary (day, is_bot, views, uv_hll) VALUES "
          f"('{day_s}', false, {human_pv}, decode('{h_hll}', 'hex')), "
          f"('{day_s}', true, {bot_pv}, decode('{b_hll}', 'hex')) "
          f"ON CONFLICT (day, is_bot) DO NOTHING;")

    # Regions (human + bot)
    r_sh = int(round(human_pv * 0.34))
    r_bj = int(round(human_pv * 0.22))
    r_gd = int(round(human_pv * 0.15))
    r_us = int(round(human_pv * 0.13))
    r_jp = int(round(human_pv * 0.10))
    r_unk = max(1, human_pv - (r_sh + r_bj + r_gd + r_us + r_jp))
    print("INSERT INTO public.site_traffic_daily (day, region, is_bot, views) VALUES "
          f"('{day_s}','CN-SH',false,{r_sh}),('{day_s}','CN-BJ',false,{r_bj}),('{day_s}','CN-GD',false,{r_gd}),"
          f"('{day_s}','US',false,{r_us}),('{day_s}','JP',false,{r_jp}),('{day_s}','unknown',false,{r_unk}),"
          f"('{day_s}','US',true,{max(1, bot_pv // 2)}),('{day_s}','unknown',true,{max(1, bot_pv - bot_pv // 2)}) "
          "ON CONFLICT (day, region, is_bot) DO NOTHING;")

    # Canonical paths (linked to seeded published articles 1 & 2)
    p_home = int(round(human_pv * 0.32))
    p_a1 = int(round(human_pv * 0.34))
    p_a2 = int(round(human_pv * 0.18))
    p_arch = int(round(human_pv * 0.10))
    p_about = max(1, human_pv - (p_home + p_a1 + p_a2 + p_arch))
    b_rss = max(1, int(round(bot_pv * 0.45)))
    b_a1 = max(1, int(round(bot_pv * 0.20)))
    b_a2 = max(1, int(round(bot_pv * 0.10)))
    b_home = max(1, bot_pv - b_rss - b_a1 - b_a2)
    print("INSERT INTO public.site_traffic_path_daily (day, path, is_bot, views) VALUES "
          f"('{day_s}','/',false,{p_home}),('{day_s}','/article/1',false,{p_a1}),('{day_s}','/article/2',false,{p_a2}),"
          f"('{day_s}','/archive',false,{p_arch}),('{day_s}','/about',false,{p_about}),"
          f"('{day_s}','/feed/rss.xml',true,{b_rss}),('{day_s}','/article/1',true,{b_a1}),"
          f"('{day_s}','/article/2',true,{b_a2}),('{day_s}','/',true,{b_home}) "
          "ON CONFLICT (day, path, is_bot) DO NOTHING;")

    # Per-article regional breakdown (distinct distributions for article 1 vs article 2, verbatim without folding)
    a1_sh = max(1, int(round(p_a1 * 0.36)))
    a1_bj = max(1, int(round(p_a1 * 0.24)))
    a1_us = max(1, int(round(p_a1 * 0.16)))
    a1_jp = max(1, int(round(p_a1 * 0.10)))
    a1_gd = max(1, int(round(p_a1 * 0.08)))
    a1_unk = max(1, p_a1 - (a1_sh + a1_bj + a1_us + a1_jp + a1_gd))
    a2_gd = max(1, int(round(p_a2 * 0.34)))
    a2_sh = max(1, int(round(p_a2 * 0.24)))
    a2_jp = max(1, int(round(p_a2 * 0.17)))
    a2_us = max(1, int(round(p_a2 * 0.12)))
    a2_bj = max(1, int(round(p_a2 * 0.08)))
    a2_unk = max(1, p_a2 - (a2_gd + a2_sh + a2_jp + a2_us + a2_bj))
    extra_ar = ""
    if days_ago == 0:
        extra_ar = f",('{day_s}',1,'SG',false,1),('{day_s}',2,'DE',false,2)"
    print("INSERT INTO public.site_traffic_article_region_daily (day, article_id, region, is_bot, views) VALUES "
          f"('{day_s}',1,'CN-SH',false,{a1_sh}),('{day_s}',1,'CN-BJ',false,{a1_bj}),('{day_s}',1,'US',false,{a1_us}),"
          f"('{day_s}',1,'JP',false,{a1_jp}),('{day_s}',1,'CN-GD',false,{a1_gd}),('{day_s}',1,'unknown',false,{a1_unk}),"
          f"('{day_s}',1,'US',true,{b_a1}),"
          f"('{day_s}',2,'CN-GD',false,{a2_gd}),('{day_s}',2,'CN-SH',false,{a2_sh}),('{day_s}',2,'JP',false,{a2_jp}),"
          f"('{day_s}',2,'US',false,{a2_us}),('{day_s}',2,'CN-BJ',false,{a2_bj}),('{day_s}',2,'unknown',false,{a2_unk}),"
          f"('{day_s}',2,'unknown',true,{b_a2}){extra_ar} "
          "ON CONFLICT (day, article_id, region, is_bot) DO NOTHING;")

    # Referrers & Feed channels (only initial entry visits ~58% of PV + feed fetches)
    entries = max(10, int(round(human_pv * 0.58)))
    rf_dir = max(1, int(round(entries * 0.36)))
    rf_goo = max(1, int(round(entries * 0.24)))
    rf_bing = max(1, int(round(entries * 0.10)))
    rf_gh = max(1, int(round(entries * 0.18)))
    rf_hn = max(1, entries - (rf_dir + rf_goo + rf_bing + rf_gh))
    fd_rss = max(1, int(round(b_rss * 0.65)))
    fd_atom = max(1, int(round(b_rss * 0.25)))
    fd_json = max(1, b_rss - fd_rss - fd_atom)
    print("INSERT INTO public.site_traffic_referrer_daily (day, channel, domain, views) VALUES "
          f"('{day_s}',0,'direct',{rf_dir}),('{day_s}',1,'google.com',{rf_goo}),('{day_s}',1,'bing.com',{rf_bing}),"
          f"('{day_s}',2,'github.com',{rf_gh}),('{day_s}',2,'news.ycombinator.com',{rf_hn}),"
          f"('{day_s}',3,'rss',{fd_rss}),('{day_s}',3,'atom',{fd_atom}),('{day_s}',3,'json',{fd_json}) "
          "ON CONFLICT (day, channel, domain) DO NOTHING;")

    # Clients: device x browser x is_bot
    c_dc = max(1, int(round(human_pv * 0.38)))
    c_ds = max(1, int(round(human_pv * 0.16)))
    c_df = max(1, int(round(human_pv * 0.11)))
    c_de = max(1, int(round(human_pv * 0.08)))
    c_ms = max(1, int(round(human_pv * 0.14)))
    c_mc = max(1, int(round(human_pv * 0.09)))
    c_ts = max(1, human_pv - (c_dc + c_ds + c_df + c_de + c_ms + c_mc))
    b_crawler = max(1, bot_pv - b_rss)
    print("INSERT INTO public.site_traffic_client_daily (day, device, browser, is_bot, views) VALUES "
          f"('{day_s}',0,1,false,{c_dc}),('{day_s}',0,2,false,{c_ds}),('{day_s}',0,3,false,{c_df}),('{day_s}',0,4,false,{c_de}),"
          f"('{day_s}',1,2,false,{c_ms}),('{day_s}',1,1,false,{c_mc}),('{day_s}',2,2,false,{c_ts}),"
          f"('{day_s}',3,5,true,{b_crawler}),('{day_s}',3,6,true,{b_rss}) "
          "ON CONFLICT (day, device, browser, is_bot) DO NOTHING;")

# 2. Seed 48 hours of hourly traffic (for 24h hourly curve + previous-24h comparison)
for hours_ago in range(47, -1, -1):
    hr = now_utc - datetime.timedelta(hours=hours_ago)
    hr_s = hr.strftime("%Y-%m-%dT%H:00:00Z")
    diurnal = 0.55 + 0.65 * (0.5 + 0.5 * math.sin((hr.hour - 4) * math.pi / 12.0))
    boost = 1.18 if hours_ago < 24 else 1.0
    hpv = max(2, int(round(9 * diurnal * boost)))
    huv = max(1, int(round(hpv * 0.65)))
    bpv = max(1, int(round(2.5 * boost)))
    buv = max(1, int(round(bpv * 0.5)))
    hh = make_hll_hex(f"hr-h-{hr_s}", huv)
    bh = make_hll_hex(f"hr-b-{hr_s}", buv)
    print(f"INSERT INTO public.site_traffic_hourly (hour_utc, is_bot, views, uv_hll) VALUES "
          f"('{hr_s}', false, {hpv}, decode('{hh}', 'hex')), "
          f"('{hr_s}', true, {bpv}, decode('{bh}', 'hex')) "
          f"ON CONFLICT (hour_utc, is_bot) DO NOTHING;")

print("COMMIT;")
PY
  fi

  if db_empty "public.site_page_content WHERE revision > 0"; then
    apply_seed_sql <<'SQL'
BEGIN;

WITH p AS (
  SELECT id FROM public.blog_user WHERE name = 'dev-admin' AND role = 'admin' LIMIT 1
), seeded(slug, markdown) AS (
  VALUES
    ('about', E'这是一个运行在 **FsusBlogV3** 上的本地演示站点，基于纯 C++23 Named Modules、PostgreSQL 18 与 FsusUI 2.0，面向长期写作、可验证发布与极简阅读体验。\n\n## 技术特点\n\n- **零外部依赖 C++23 原生引擎**：自研 HTTP/1.1、WebSocket、HTTP/2、HTTP/3/QUIC、PQ-TLS 1.3 与 PostgreSQL 18 线协议客户端。\n- **AEDS v2 二进制协议与后量子安全**：全链路二进制帧传输，内置 ML-KEM-768、ML-DSA-65、SLH-DSA-192s、Passkey Step-Up、Scoped PoW 与严格 CSP。\n- **即时在线编辑与验签外观**：站点配置、固定页面与 ML-DSA-65 签名主题包可在 `/admin/site` 经 Passkey 验证后热刷新生效。\n\n> 提示：你现在就可以在管理后台的「站点页面」里修改本页内容，并实时预览 Markdown 渲染效果。\n'),
    ('privacy', E'本站坚持最小化数据收集原则，不嵌入第三方广告或跨站追踪脚本。\n\n## 数据处理说明\n\n1. **公开阅读**：浏览公开文章与归档无需注册，也不写入个人身份 Cookie。\n2. **通行密钥与会话**：仅在主动登录时保存必要的 SHA-384 安全会话凭据与设备 ML-DSA-65 绑定。\n3. **评论与站内信**：仅用于站点互动展示、零知识匿名凭证与必要的反滥用防护。\n')
), updated AS (
  UPDATE public.site_page_content AS target
  SET revision = 1, markdown = seeded.markdown
  FROM seeded
  WHERE target.slug = seeded.slug AND target.revision = 0
  RETURNING target.slug, target.revision, target.markdown
)
INSERT INTO public.site_page_publish_audit (slug, revision, principal_id, previous_digest, next_digest, happened_at)
SELECT updated.slug, updated.revision, p.id, pg_catalog.sha384(''::bytea), pg_catalog.sha384(convert_to(updated.markdown, 'UTF8')), clock_timestamp()
FROM updated CROSS JOIN p;

COMMIT;
SQL
  fi
fi

# Opt-in local dev admin session (purely database-level fixture for dev-admin; zero server auth bypass).
if (( dev_admin_session )); then
  ensure_dev_admin
  dev_admin_cookie=$(openssl rand -hex 32)
  "${psql_db[@]}" <<SQL >/dev/null
BEGIN;
INSERT INTO public.passkey_subject (user_id, user_handle)
SELECT id, decode(repeat('11', 32), 'hex') FROM public.blog_user WHERE name = 'dev-admin' AND role = 'admin'
ON CONFLICT (user_id) DO NOTHING;
INSERT INTO public.passkey_credential (credential_id, user_id, public_key, sign_count, backup_eligible, backed_up)
SELECT decode('64657661646d696e', 'hex'), id, decode('64657661646d696e', 'hex'), 0, false, false
FROM public.blog_user WHERE name = 'dev-admin' AND role = 'admin'
ON CONFLICT (credential_id) DO NOTHING;
DELETE FROM public.user_session WHERE user_id IN (SELECT id FROM public.blog_user WHERE name = 'dev-admin' AND role = 'admin');
WITH p AS (
  SELECT id, generation FROM public.blog_user WHERE name = 'dev-admin' AND role = 'admin'
), si AS (
  INSERT INTO public.admin_sign_in (principal_id, started_at, expires_at)
  SELECT id, clock_timestamp(), clock_timestamp() + interval '24 hours' FROM p
  RETURNING principal_id, id
)
INSERT INTO public.user_session (digest, user_id, generation, expires_at, passkey_credential_id, sign_in_id)
SELECT pg_catalog.sha384(decode('$dev_admin_cookie', 'hex')), p.id, p.generation, clock_timestamp() + interval '24 hours', decode('64657661646d696e', 'hex'), si.id
FROM p JOIN si ON si.principal_id = p.id;
COMMIT;
SQL
  printf '%s\n' "$dev_admin_cookie" | write_secret "$dev_root/dev-admin-session.txt"
fi

# When reusing persisted .dev-data/ without --seed, still surface Passkey status or refresh un-enrolled tickets.
refresh_existing_dev_identities

# Export persisted runtime configuration and optional seeded capabilities so restarts reuse them automatically.
export FSUSBLOG_DATA_DIR="$site_data"
export FSUSBLOG_SITE_PAGES="$site_pages_dir"
export FSUSBLOG_CHECKPOINT_ARCHIVE_PATH="$site_data/checkpoints"
export FSUSBLOG_PUBLIC_ORIGIN="${FSUSBLOG_PUBLIC_ORIGIN:-http://localhost:$web_port}"
export FSUSBLOG_PASSKEY_ORIGIN="${FSUSBLOG_PASSKEY_ORIGIN:-$FSUSBLOG_PUBLIC_ORIGIN}"
export FSUSBLOG_SITE_TRAFFIC="${FSUSBLOG_SITE_TRAFFIC:-1}"
export FSUSBLOG_SITE_TRAFFIC_COLLECT="${FSUSBLOG_SITE_TRAFFIC_COLLECT:-1}"

if [[ -d "$appearance_dir" ]] && [[ -f "$appearance_trust_env" ]]; then
  export FSUSBLOG_APPEARANCE_ROOT="$appearance_dir"
  set -a
  # shellcheck disable=SC1090
  source "$appearance_trust_env"
  set +a
fi

if [[ -f "$traffic_regions_file" ]]; then
  export FSUSBLOG_SITE_TRAFFIC_REGIONS="$traffic_regions_file"
fi

if [[ -f "$signing_env" ]]; then
  set -a
  # shellcheck disable=SC1090
  source "$signing_env"
  set +a
fi

if (( db_only )); then
  printf '\n=== FsusBlogV3 Local Dev PostgreSQL Ready ===\n'
  for var in FSUSBLOG_DB FSUSBLOG_PG_SSLMODE FSUSBLOG_DATA_DIR FSUSBLOG_SITE_PAGES FSUSBLOG_PUBLIC_ORIGIN FSUSBLOG_PASSKEY_ORIGIN FSUSBLOG_APPEARANCE_ROOT FSUSBLOG_SITE_TRAFFIC_REGIONS FSUSBLOG_SIGNING_KEY_ID FSUSBLOG_SIGNING_KEY_PATH; do
    if [[ -n "${!var:-}" ]]; then
      printf '  %s=%s\n' "$var" "${!var}"
    fi
  done
  [[ -n "$admin_bootstrap_key" ]] && printf '  Admin bootstrap key (dev-admin, 10m): %s\n' "$admin_bootstrap_key"
  (( admin_passkey_enrolled )) && [[ -z "$dev_admin_cookie" ]] && printf '  Admin identity    : dev-admin (Passkey enrolled — sign in directly at /login)\n'
  [[ -n "$reader_login_ticket" ]] && printf '  Reader login ticket (dev-reader, 15m): %s\n' "$reader_login_ticket"
  (( reader_passkey_enrolled )) && printf '  Reader identity   : dev-reader (Passkey enrolled — sign in directly at /login)\n'
  [[ -n "$dev_admin_cookie" ]] && printf '  Dev admin cookie (fsus-v2-session on localhost:%s): %s\n' "$web_port" "$dev_admin_cookie"
  printf '\nPress Ctrl+C to stop PostgreSQL (data persists in .dev-data/).\n'
  if (( started_pg )); then
    while true; do sleep 60; done
  fi
  exit 0
fi

export FSUSBLOG_WEB_DIST_DIR="$repo/web"
[[ -f "$repo/web/dist/index.html" ]] && export FSUSBLOG_WEB_DIST_DIR="$repo/web/dist"

printf '[dev] Starting fsusblog-server on http://127.0.0.1:%s...\n' "$api_port"
"$server_bin" --host 127.0.0.1 --port "$api_port" &
server_pid=$!

wait_for_dev_http() {
  local count=$1 url=$2 child=$3 failure=$4 expect_code=${5:-}
  local status
  for _ in $(seq 1 "$count"); do
    status=$(curl -s -o /dev/null -w '%{http_code}' "$url" || true)
    if [[ -n "$expect_code" ]]; then
      if [[ "$status" == "$expect_code" ]]; then return 0; fi
    elif [[ "$status" != "000" && -n "$status" ]]; then
      return 0
    fi
    if ! kill -0 "$child" 2>/dev/null; then
      printf '%s\n' "$failure" >&2
      exit 1
    fi
    sleep 0.25
  done
  printf '%s (timed out waiting for %s)\n' "$failure" "$url" >&2
  exit 1
}

wait_for_dev_http 80 "http://127.0.0.1:$api_port/health/ready" "$server_pid" '[dev] fsusblog-server exited before becoming ready.' 204

if [[ ! -d "$repo/web/node_modules" ]]; then
  printf '[dev] Installing frontend dependencies in web/...\n'
  (cd "$repo/web" && pnpm install --frozen-lockfile)
fi

printf '[dev] Starting Vite HMR dev server on port %s (proxying to http://127.0.0.1:%s)...\n' "$web_port" "$api_port"
(
  cd "$repo/web"
  FSUS_SERVER_URL="http://127.0.0.1:$api_port" \
  FSUS_WEB_PORT="$web_port" \
  pnpm run dev
) &
web_pid=$!

wait_for_dev_http 40 "http://localhost:$web_port/" "$web_pid" '[dev] Vite dev server exited early.'

printf '\n========================================================================\n'
printf ' FsusBlogV3 Dev + HMR Ready\n'
printf '========================================================================\n'
printf ' Site (HMR)        : http://localhost:%s/\n' "$web_port"
printf ' Unified login     : http://localhost:%s/login\n' "$web_port"
printf ' Admin console     : http://localhost:%s/admin/site\n' "$web_port"
printf ' Traffic analytics : http://localhost:%s/admin/analytics\n' "$web_port"
printf ' Backend API       : http://127.0.0.1:%s\n' "$api_port"
printf ' PostgreSQL 18     : %s\n' "$FSUSBLOG_DB"
if (( reused_dev_data )); then
  printf ' Local data state  : .dev-data/ preserved (existing articles, settings & Passkeys kept)\n'
else
  printf ' Local data state  : .dev-data/ initialized fresh\n'
fi
printf ' AEDS console debug: __fsusDebug.aeds(true)  (in browser DevTools)\n'
if [[ -n "$admin_bootstrap_key" && -z "$dev_admin_cookie" ]]; then
  printf '%s\n' '------------------------------------------------------------------------'
  printf ' Admin bootstrap key (dev-admin, 10m): %s\n' "$admin_bootstrap_key"
elif (( admin_passkey_enrolled )) && [[ -z "$dev_admin_cookie" ]]; then
  printf '%s\n' '------------------------------------------------------------------------'
  printf ' Admin identity    : dev-admin (Passkey enrolled — sign in directly at /login)\n'
fi
if [[ -n "$reader_login_ticket" ]]; then
  printf ' Reader login ticket (dev-reader, 15m): %s\n' "$reader_login_ticket"
elif (( reader_passkey_enrolled )); then
  printf ' Reader identity   : dev-reader (Passkey enrolled — sign in directly at /login)\n'
fi
if [[ -n "$dev_admin_cookie" ]]; then
  printf '%s\n' '------------------------------------------------------------------------'
  printf ' Dev admin session cookie (24h, set on http://localhost:%s):\n' "$web_port"
  printf '   Cookie name : fsus-v2-session\n'
  printf '   Cookie value: %s\n' "$dev_admin_cookie"
  printf '   Saved in    : .dev-data/dev-admin-session.txt\n'
  printf '   Note        : --admin-session provisions a dev Passkey fixture for dev-admin;\n'
  printf '                 run without --admin-session to test first-time admin Passkey setup.\n'
fi
printf '========================================================================\n'
printf 'Press Ctrl+C to stop Vite, fsusblog-server, and PostgreSQL cleanly.\n\n'

wait "$server_pid" "$web_pid"
