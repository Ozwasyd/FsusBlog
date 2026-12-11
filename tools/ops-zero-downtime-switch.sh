#!/usr/bin/env bash
set -euo pipefail

# FsusBlogV3 Blue/Green Zero-Downtime Switch Helper
# Usage: ./tools/ops-zero-downtime-switch.sh <CANDIDATE_URL> <ACTIVE_ADMIN_URL> <RELEASE_ID>

CANDIDATE_URL="${1:?Usage: ops-zero-downtime-switch.sh <CANDIDATE_URL> <ACTIVE_ADMIN_URL> <RELEASE_ID>}"
ACTIVE_ADMIN_URL="${2:?Missing ACTIVE_ADMIN_URL}"
RELEASE_ID="${3:?Missing RELEASE_ID}"
CANDIDATE_URL="${CANDIDATE_URL%/}"

echo "[1/3] Probing candidate readiness at ${CANDIDATE_URL}/readyz ..."
for i in $(seq 1 30); do
    if curl -fsS --max-time 5 "${CANDIDATE_URL}/readyz" >/dev/null 2>&1; then
        echo "Candidate is READY on attempt ${i}."
        break
    fi
    if [[ "$i" -eq 30 ]]; then
        echo "Error: Candidate failed readiness check after 30 attempts. Check publication lease ownership and snapshot readiness." >&2
        exit 1
    fi
    sleep 1
done

echo "[2/3] Verifying candidate public health at ${CANDIDATE_URL}/healthz ..."
curl -fsS --max-time 5 "${CANDIDATE_URL}/healthz" >/dev/null

echo "[3/3] Candidate ${RELEASE_ID} verified. Point reverse proxy upstream to ${CANDIDATE_URL} and call POST ${ACTIVE_ADMIN_URL}/api/ops/deployment/activate with {\"releaseId\":\"${RELEASE_ID}\"} followed by /api/ops/deployment/drain."
