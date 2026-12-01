# CI Pipeline Guide

> **Role**: Development and CI operations guide
> **Audience**: Contributors and maintainers
> **Authority**: Defined in `.github/workflows/ci.yml` and `tools/ops-verify-release.sh`.

FsusBlogV3 enforces continuous integration via GitHub Actions on every push to `main`, every Pull Request targeting `main`, and manual `workflow_dispatch` triggers (with per-ref concurrency cancellation).

## 1. CI Job Matrix (`.github/workflows/ci.yml`)

| Job ID | Runner | Toolchain & Runtime | Checks Executed |
| --- | --- | --- | --- |
| `docs` | `ubuntu-latest` | Python 3 (stdlib only) | `python3 tools/check-docs.py` — validates links, `docs/` root hygiene, `.DS_Store` cleanliness, index coverage, metadata headers, and 100% `FSUSBLOG_*` / C++23 module / CLI / SQL parity |
| `linux-x86_64` | `ubuntu-24.04` (20 min timeout) | Clang 19 + `lld-19` + `libc++-19-dev` + PGDG PostgreSQL 18 | 1. `python3 tools/build.py --clean --run-selftest --pg-bench`<br>2. `PG_BIN=/usr/lib/postgresql/18/bin python3 tools/bench_pg18.py`<br>3. `PG_BIN=/usr/lib/postgresql/18/bin python3 tools/verify_pg18_e2e.py` |
| `macos-arm64` | `macos-15` (25 min timeout) | Homebrew LLVM + `libc++` + Homebrew `postgresql@18` | 1. `python3 tools/build.py --clean --run-selftest --pg-bench`<br>2. `PG_BIN="$(brew --prefix postgresql@18)/bin" python3 tools/bench_pg18.py`<br>3. `PG_BIN="$(brew --prefix postgresql@18)/bin" python3 tools/verify_pg18_e2e.py` |

## 2. Reproducing CI Locally

### Full Linux / macOS Backend Gate

```sh
# 1. Documentation & factual parity gate
python3 tools/check-docs.py

# 2. Clean -O3 ThinLTO build + 42 native self-test suites + pgbench binary
python3 tools/build.py --clean --run-selftest --pg-bench

# 3. Isolated vanilla PostgreSQL 18 EXPLAIN & wire-engine benchmark proof
python3 tools/bench_pg18.py

# 4. Isolated PostgreSQL 18 full V1+V2+V3 end-to-end suite
python3 tools/verify_pg18_e2e.py
```

Alternatively, run [`tools/ops-verify-release.sh`](../../tools/ops-verify-release.sh) to execute steps 2 and 4 sequentially.

### Frontend Local Gate (`web/`)

```sh
pnpm --dir web/src/Web install --frozen-lockfile
pnpm --dir web/src/Web typecheck
pnpm --dir web/src/Web build
```

*(Frontend `typecheck`, `build`, and Playwright browser E2E are tracked as release-exit gates in [Release Readiness Matrix](../releases/readiness.md) and are not yet wired into `.github/workflows/ci.yml`.)*

## 3. Common CI Failure Triage

- **Clang / `libc++` module errors**: Verify `CLANGXX` and `STD_CPPM` match the exact same LLVM major version (`19` or `20`). On Linux Clang 19, `tools/build.py` automatically appends `-fexperimental-library` for `std::jthread`.
- **`fsus.resources` or `fsus.wire.generated` mismatch**: After editing `sql/`, `contracts/`, or `data/`, regenerate with `python3 tools/generate_wire.py` and `python3 tools/embed_resources.py` before committing.
- **PostgreSQL 18 binary lookup**: Ensure `PG_BIN` points to vanilla PostgreSQL 18 (`initdb`, `pg_ctl`, `postgres`). Both `bench_pg18.py` and `verify_pg18_e2e.py` spawn ephemeral isolated clusters inside temporary directories and tear them down automatically on exit.
- **Documentation parity failure**: `python3 tools/check-docs.py` prints exact file, line, or missing symbol (env var, `fsus.*` module, CLI command, or SQL file) to `stderr`.
