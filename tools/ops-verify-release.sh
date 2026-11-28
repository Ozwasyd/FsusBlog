#!/usr/bin/env bash
set -euo pipefail

# FsusBlogV3 Full Release Verification Gate (Clean ThinLTO Build + Self-Tests + Isolated PG 18 E2E)
REPO_ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$REPO_ROOT"

echo "[1/2] Running clean C++23 ThinLTO build & native module self-test suite..."
python3 tools/build.py --clean --run-selftest

echo "[2/2] Running isolated PostgreSQL 18 full V1+V2+V3 end-to-end verification..."
python3 tools/verify_pg18_e2e.py

echo "FsusBlogV3 release verification gate PASSED!"
