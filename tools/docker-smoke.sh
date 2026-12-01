#!/usr/bin/env bash
# End-to-end static, native-library, CLI, and PostgreSQL 18 smoke verification for a built FsusBlog v2 Docker image.
set -euo pipefail

usage() {
  cat >&2 <<'EOF'
Usage: tools/docker-smoke.sh IMAGE [--platform PLATFORM]... [--expected-commit SHA] [--expected-version VERSION]
EOF
  exit 2
}

[[ $# -ge 1 ]] || usage
image=$1
shift

platforms=()
expected_commit=""
expected_version=""
while [[ $# -gt 0 ]]; do
  case "$1" in
    --platform)
      [[ $# -ge 2 ]] || usage
      platforms+=("$2")
      shift 2
      ;;
    --expected-commit)
      [[ $# -ge 2 ]] || usage
      expected_commit=$2
      shift 2
      ;;
    --expected-version)
      [[ $# -ge 2 ]] || usage
      expected_version=$2
      shift 2
      ;;
    *) usage ;;
  esac
done

if [[ ${#platforms[@]} -eq 0 ]]; then
  case "$(uname -m)" in
    x86_64|amd64) platforms=("linux/amd64") ;;
    arm64|aarch64) platforms=("linux/arm64") ;;
    *) echo "Unsupported host architecture: $(uname -m)" >&2; exit 2 ;;
  esac
fi

for cmd in docker curl grep awk; do
  command -v "$cmd" >/dev/null || { echo "Missing required command: $cmd" >&2; exit 2; }
done

net="fsusv2-smoke-$$"
pg_ctr="fsusv2-smoke-pg-$$"
srv_ctr="fsusv2-smoke-srv-$$"
scratch="$(mktemp -d "${TMPDIR:-/tmp}/fsusv2-docker-smoke.XXXXXXXX")"
chmod 755 "$scratch"

cleanup() {
  docker rm -f "$srv_ctr" "$pg_ctr" >/dev/null 2>&1 || true
  docker network rm "$net" >/dev/null 2>&1 || true
  rm -rf -- "$scratch"
}
trap cleanup EXIT

echo "=== 1. OCI labels & secret non-leakage ==="
labels="$(docker image inspect "$image" --format '{{json .Config.Labels}}')"
printf '%s\n' "$labels"
if [[ -n "$expected_commit" ]]; then
  actual_rev="$(docker image inspect "$image" --format '{{index .Config.Labels "org.opencontainers.image.revision"}}')"
  test "$actual_rev" = "$expected_commit"
fi
if [[ -n "$expected_version" ]]; then
  actual_ver="$(docker image inspect "$image" --format '{{index .Config.Labels "org.opencontainers.image.version"}}')"
  test "$actual_ver" = "$expected_version"
fi
if docker history --no-trunc "$image" | grep -E '(gho_|ghp_|github_pat_|_authToken)'; then
  echo "ERROR: secret-like token pattern detected in image history." >&2
  exit 1
fi
echo "History secret check: CLEAN"

echo "=== 2. Static payload & native library checks ==="
for plat in "${platforms[@]}"; do
  case "$plat" in
    linux/amd64) rid="linux-x64" ;;
    linux/arm64) rid="linux-arm64" ;;
    *) echo "Unsupported platform: $plat" >&2; exit 2 ;;
  esac
  echo "--- Static checks: $plat ($rid) ---"
  commit_check="true"
  if [[ -n "$expected_commit" ]]; then
    commit_check="grep -Fx 'fsusblog_commit=${expected_commit}' /app/release.txt"
  fi
  docker run --rm --platform "$plat" --entrypoint sh "$image" -ceu "
    test \"\$(id -u)\" = 1654
    test -d /var/lib/fsusblog -a -w /var/lib/fsusblog
    test ! -w /app/server/FsusBlog.V2.Server.dll
    ${commit_check}
    grep -Fx 'server_rid=${rid}' /app/release.txt
    grep -Fx 'heading_parser=server/libfsus_author_heading.so' /app/release.txt
    cd /app && sha256sum -c /app/payload.sha256 >/dev/null
    ldd /app/server/libfsus_author_heading.so > /tmp/ldd_heading.txt
    cat /tmp/ldd_heading.txt
    ! grep 'not found' /tmp/ldd_heading.txt
    ldd /app/server/runtimes/${rid}/native/libSkiaSharp.so > /tmp/ldd_skia.txt
    cat /tmp/ldd_skia.txt
    ! grep 'not found' /tmp/ldd_skia.txt
    ! find /app /home -name '*.npmrc' 2>/dev/null | grep .
  "
  echo "OK static+native checks: $plat"
done

echo "=== 3. Isolated PostgreSQL 18 CLI + Server runtime smoke ==="
docker network create "$net" >/dev/null
docker run -d --name "$pg_ctr" --network "$net" \
  -e POSTGRES_USER=fsusblog \
  -e POSTGRES_PASSWORD=smoke_pass_only \
  -e POSTGRES_DB=postgres \
  postgres:18-alpine >/dev/null

pg_ready=0
for _ in $(seq 1 30); do
  if docker exec "$pg_ctr" pg_isready -U fsusblog -d postgres >/dev/null 2>&1; then
    pg_ready=1
    break
  fi
  sleep 1
done
test "$pg_ready" = "1"

wait_ready() {
  local port=$1
  for _ in $(seq 1 40); do
    code="$(curl -sS -o /dev/null -w '%{http_code}' "http://127.0.0.1:${port}/health/ready" 2>/dev/null || echo 000)"
    if [[ "$code" == "204" ]]; then
      return 0
    fi
    sleep 1
  done
  return 1
}

for plat in "${platforms[@]}"; do
  db="smoke_${plat##*/}"
  echo "--- Runtime E2E smoke: $plat (db=$db) ---"
  docker exec "$pg_ctr" psql -U fsusblog -d postgres -v ON_ERROR_STOP=1 -c "CREATE DATABASE ${db};" >/dev/null
  conn="Host=${pg_ctr};Port=5432;Username=fsusblog;Password=smoke_pass_only;Database=${db}"

  plan_file="${scratch}/${db}-plan.json"
  docker run --rm --platform "$plat" --network "$net" \
    -e "FSUSBLOG_DB=${conn}" \
    --entrypoint dotnet "$image" /app/cli/FsusBlog.V2.Cli.dll plan > "$plan_file"
  chmod 644 "$plan_file"
  docker run --rm --platform "$plat" --network "$net" \
    -e "FSUSBLOG_DB=${conn}" \
    -v "${plan_file}:/tmp/plan.json:ro" \
    --entrypoint dotnet "$image" /app/cli/FsusBlog.V2.Cli.dll apply /tmp/plan.json >/dev/null
  docker run --rm --platform "$plat" --network "$net" \
    -e "FSUSBLOG_DB=${conn};Options=-c default_transaction_read_only=on" \
    --entrypoint dotnet "$image" /app/cli/FsusBlog.V2.Cli.dll verify >/dev/null
  echo "CLI plan/apply/verify: OK ($plat)"

  docker rm -f "$srv_ctr" >/dev/null 2>&1 || true
  docker run -d --name "$srv_ctr" --platform "$plat" --network "$net" \
    -p 127.0.0.1::8080 \
    -e "FSUSBLOG_DB=${conn}" \
    "$image" >/dev/null
  port="$(docker port "$srv_ctr" 8080/tcp | head -n 1 | awk -F: '{print $NF}')"

  if ! wait_ready "$port"; then
    echo "Server failed to become ready on ${plat}:" >&2
    docker logs "$srv_ctr" >&2
    exit 1
  fi
  echo "/health/ready: 204 OK ($plat)"

  curl -fsS -D "${scratch}/${db}-headers.txt" -o "${scratch}/${db}-index.html" "http://127.0.0.1:${port}/"
  grep -qi '^content-security-policy:' "${scratch}/${db}-headers.txt"
  grep -qi '^x-content-type-options: nosniff' "${scratch}/${db}-headers.txt"
  grep -qi '^referrer-policy: same-origin' "${scratch}/${db}-headers.txt"
  grep -q 'id="app"' "${scratch}/${db}-index.html"

  for ep in "/integrity/keys.json" "/manifest.webmanifest" "/assets/favicon/favicon.svg" "/assets/favicon/favicon.ico" "/assets/favicon/favicon-dark.ico" "/archive" "/search"; do
    st="$(curl -sS -o "${scratch}/${db}-ep.out" -w '%{http_code}' "http://127.0.0.1:${port}${ep}")"
    test "$st" = "200"
  done
  curl -fsS "http://127.0.0.1:${port}/integrity/keys.json" | grep -q '"keys"'

  for ep in "/api/binary/article/list/home/1/10.aeds" "/api/v2/public/index.aeds" "/api/binary/system/seo"; do
    st_aeds="$(curl -sS -D "${scratch}/${db}-aeds.hdr" -o "${scratch}/${db}-aeds.bin" -w '%{http_code}' "http://127.0.0.1:${port}${ep}")"
    test "$st_aeds" = "200"
    grep -qi 'content-type: application/octet-stream' "${scratch}/${db}-aeds.hdr"
  done

  docker restart "$srv_ctr" >/dev/null
  port="$(docker port "$srv_ctr" 8080/tcp | head -n 1 | awk -F: '{print $NF}')"
  if ! wait_ready "$port"; then
    echo "Server failed to recover after restart on ${plat}:" >&2
    docker logs "$srv_ctr" >&2
    exit 1
  fi
  echo "Restart consistency (/health/ready=204): OK ($plat)"
  docker rm -f "$srv_ctr" >/dev/null
done

echo "Docker smoke verification passed for: ${platforms[*]}"
