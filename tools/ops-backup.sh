#!/usr/bin/env bash
set -euo pipefail

# FsusBlogV3 Offline Deterministic Backup Script
# Usage: FSUSBLOG_DB=... ./tools/ops-backup.sh /path/to/backup-dir

OUT_DIR="${1:-./backups/$(date -u +%Y%m%dT%H%M%SZ)}"
CLI_BIN="${FSUSBLOG_CLI_BIN:-$(cd "$(dirname "$0")/.." && pwd)/build/bin/fsusblog-cli}"

if [[ -z "${FSUSBLOG_DB:-}" ]]; then
    echo "Error: FSUSBLOG_DB must be set." >&2
    exit 1
fi
if [[ ! -x "$CLI_BIN" ]]; then
    echo "Error: fsusblog-cli not executable at $CLI_BIN" >&2
    exit 1
fi

mkdir -p "$OUT_DIR"
chmod 700 "$OUT_DIR"

echo "[1/3] Measuring deterministic database & media manifest..."
"$CLI_BIN" backup measure > "$OUT_DIR/manifest.json"

echo "[2/3] Dumping PostgreSQL 18 archive..."
if command -v pg_dump >/dev/null 2>&1; then
    pg_dump --format=custom --no-owner --no-acl --dbname="$FSUSBLOG_DB" --file="$OUT_DIR/database.pgdump"
else
    echo "Warning: pg_dump not found in PATH; only manifest.json was recorded." >&2
fi

echo "[3/3] Computing SHA-256 checksums..."
(cd "$OUT_DIR" && shasum -a 256 * > SHA256SUMS)
echo "Backup complete: $OUT_DIR"
