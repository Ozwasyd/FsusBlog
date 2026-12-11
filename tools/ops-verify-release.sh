#!/usr/bin/env bash
set -euo pipefail

# FsusBlogV3 Full Release Verification Gate (Static + Clean ThinLTO Build + Native + PG18 Integration + EXPLAIN + Full E2E)
REPO_ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$REPO_ROOT"

python3 tools/test.py full --clean --portable "$@"

echo "FsusBlogV3 release verification gate PASSED!"
