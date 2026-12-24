# CI Pipeline Guide

> **Role**: Development and CI operations guide
> **Audience**: Contributors and maintainers
> **Authority**: Defined in `.github/workflows/ci.yml`, `.github/workflows/nightly.yml`, `.github/workflows/release-candidate.yml`, and `tools/ops-verify-release.sh`.

FsusBlogV3 enforces continuous integration via GitHub Actions on every push to `main`, every Pull Request targeting `main`, and manual `workflow_dispatch` triggers (with per-ref concurrency cancellation), complemented by a scheduled Nightly full-regression workflow.

## 1. PR & Main CI Job Matrix (`.github/workflows/ci.yml`)

| Job ID | Runner | Toolchain & Runtime | Checks Executed |
| --- | --- | --- | --- |
| `static` | `ubuntu-latest` (5 min timeout) | Python 3 (stdlib only) | `python3 tools/test.py static` — documentation links/hygiene/code parity (`check-docs.py`), wire schema parity (`generate_wire.py --check`), embedded resource parity (`embed_resources.py --check`), and `tests/support` unit tests |
| `web` | `ubuntu-24.04` (10 min timeout) | Node 24 + `pnpm@10.33.0` (`packages: read` for `@ozwasyd/fsusui`) | `pnpm install --frozen-lockfile` + `python3 tools/test.py web --skip-playwright` (`vue-tsc --noEmit` + `vite build` with bundled Wasm fail-closed verification) |
| `linux-x86_64` | `ubuntu-24.04` (25 min timeout) | Clang 19 + `lld-19` + `libc++-19-dev` + PGDG PostgreSQL 18 | `python3 tools/test.py ci --clean --junit build/test-results` (static gate, clean `-O3` ThinLTO build, native tests, PG18 integration, PG18 EXPLAIN proof, modular PG18 E2E) + JUnit XML upload |
| `linux-arm64` | `ubuntu-24.04-arm` (25 min timeout) | Clang 19 + `lld-19` + `libc++-19-dev` + PGDG PostgreSQL 18 | `python3 tools/test.py ci --clean --junit build/test-results` (static gate, clean `-O3` ThinLTO build, native tests, PG18 integration, PG18 EXPLAIN proof, modular PG18 E2E) + JUnit XML upload |

## 2. Nightly Full-Regression Workflow (`.github/workflows/nightly.yml`)

Runs daily (`0 20 * * *` UTC) and on `workflow_dispatch`:

| Job ID | Runner | Checks Executed |
| --- | --- | --- |
| `linux-full` | `ubuntu-24.04` (40 min timeout) | `python3 tools/test.py full --clean --junit build/test-results` (includes all `full`-tier concurrency, fault-injection, 1-slot PG contention, and paused-export tests) + `python3 tools/test.py bench --suite micro,http-protocols,mixed-arrivals --no-build` |
| `linux-arm64-full` | `ubuntu-24.04-arm` (40 min timeout) | Same full regression + benchmark suite on Linux ARM64 |
| `web-playwright` | `ubuntu-24.04` (30 min timeout) | Installs Playwright Chromium, builds `prod` backend binaries, and runs `python3 tools/test.py web --no-build --junit build/test-results` across `desktop-light`, `desktop-dark`, `mobile-light`, and `mobile-dark` against an isolated PG 18 + `fsusblog-server` |

## 3. Reproducing CI Locally

```sh
# 1. Exact PR CI gate (clean -O3 ThinLTO + static + native + pg-int + pg-explain + e2e)
python3 tools/test.py ci --clean --junit build/test-results

# 2. Full regression gate (matches Nightly + release verification)
python3 tools/test.py full --clean --junit build/test-results
# Or via the release wrapper script:
./tools/ops-verify-release.sh

# 3. Frontend typecheck, Vite production build, and Playwright 4-quadrant smoke
python3 tools/test.py web --junit build/test-results
```

For fast local inner-loop iteration (disables ThinLTO):

```sh
python3 tools/test.py fast
python3 tools/test.py native --filter 'http2.*'
python3 tools/test.py e2e --filter test_06_v1_moderation_zk
```

## 4. Frozen-Commit Release Candidates

Dispatch `release-candidate.yml` with the intended stable tag and the full SHA already on the selected ref. The job rejects a SHA that differs from the dispatch commit. Packaging changes exercise the workflow on pull requests with test bundles labeled `v0.0.0`.

```sh
gh workflow run release-candidate.yml --ref main -f version=v3.0.0 -f revision="$RELEASE_REVISION"
```

The workflow uses Linux x86_64 and Linux ARM64 runners. Each builds with the [portable architecture baseline](../architecture/modules-and-build.md#compilation-flags--architecture-tuning) and runs the full clean verification, native and PostgreSQL soak tiers, benchmarks, and the production frontend build. The Linux x86_64 job also runs the four-quadrant Playwright smoke suite and public article pilot. Use the [Release Readiness Matrix](../releases/readiness.md) for the remaining interactive and target-infrastructure checks.

Each job packages its verified binaries and frontend output using `tools/release_bundle.py`, which requires a portable ThinLTO build. The job rebuilds the archive from the same inputs and compares bytes, checks the SHA-384 sidecar, and uploads the archive and checksum. Publish the downloaded archives from the successful workflow after verifying their embedded `RELEASE.json` revision against the release tag. Keep the corresponding test receipts. The job uploads candidates and has read-only repository permissions.

### Debian 11 Compatibility Candidate

Dispatch `linux-glibc231.yml` with the source commit SHA to build a Linux x86_64 candidate with Clang and libc++ 19 in Debian 11 (glibc 2.31). The job checks ELF dependencies and runs native tests, PostgreSQL 18 integration tests, and the public-content HTTP suite in the container. It then packages the binaries with the locked production frontend. The `fsusblog-candidate-linux-x86_64-glibc231` artifact contains the `v0.0.0` test archive, SHA-384 sidecar, and test receipts. Install the Bullseye LLVM runtime packages `libc++1-19`, `libc++abi1-19`, and `libunwind-19` to run the candidate on Debian 11.

## 5. Common CI Failure Triage

- **Clang / `libc++` module errors**: Verify `CLANGXX` and `STD_CPPM` match the exact same LLVM major version (`19` or `20`). On Linux Clang 19, `tools/build.py` automatically appends `-fexperimental-library` for `std::jthread`.
- **`fsus.resources` or `fsus.wire.generated` mismatch**: After editing `sql/`, `contracts/`, or `data/`, regenerate with `python3 tools/generate_wire.py` and `python3 tools/embed_resources.py` before committing. Both are verified fail-closed in `tools/test.py static`.
- **PostgreSQL 18 binary lookup**: Ensure `PG_BIN` points to vanilla PostgreSQL 18 (`initdb`, `pg_ctl`, `postgres`). All `pg-int`, `e2e`, `web`, and `bench` runs spawn ephemeral isolated clusters via `tests/support/pg_cluster.py` and tear them down automatically on exit.
- **GitHub Packages `@ozwasyd/fsusui` authentication (`web` job)**: Requires `permissions: { packages: read }` with `NODE_AUTH_TOKEN: ${{ secrets.GITHUB_TOKEN }}` matching `web/.npmrc`.
- **Documentation parity failure**: `python3 tools/check-docs.py` prints the exact file, line, or missing symbol (env var, `fsus.*` module, CLI command, or SQL file) to `stderr`.
