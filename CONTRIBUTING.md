# Contributing Guide

> **Role**: Development and collaboration guide
> **Audience**: Code and documentation contributors
> **Authority**: Non-negotiable engineering and agent rules live in [`AGENTS.md`](AGENTS.md); documentation rules live in [Documentation Architecture and Writing Policy](docs/development/documentation-policy.md).

Contributions to FsusBlogV3 are welcome. Before submitting changes, verify your local toolchain, respect repository boundaries, and run the verification tier matching your blast radius.

## 1. Local Toolchain Prerequisites

- **C++23 Compiler & Standard Library Modules**:
  - **Linux (Ubuntu 24.04)**: Clang 19 or 20, `lld`, `libc++-dev`, `libc++abi-dev` (matching `std.cppm`, e.g., `/usr/lib/llvm-19/share/libc++/v1/std.cppm`).
  - **macOS (Apple Silicon / Intel)**: Homebrew LLVM (`brew install llvm`, auto-detected at `/opt/homebrew/opt/llvm/bin/clang++`).
  - Override auto-detection via `CLANGXX`, `STD_CPPM`, and optional `LIBCXX_DIR`.
- **PostgreSQL 18**: Vanilla PostgreSQL 18 server binaries (`initdb`, `pg_ctl`, `postgres`, `psql`, `pg_dump`). Override auto-detection with `PG_BIN`. Always run tests against isolated disposable databases—never target V1 or production data.
- **Python 3**: Used by `tools/build.py`, `tools/test.py`, `tools/generate_wire.py`, `tools/embed_resources.py`, `tools/check-docs.py`, and the modular `tests/` suites (standard library only; zero pip dependencies).
- **Web Frontend (`web/`)**: Node 24 + `pnpm@10.33.0` (consuming `@ozwasyd/fsusui@2.0.0` with its bundled native Wasm assets; see [FsusUI Frontend Integration](docs/fsusui.md)).
- **Optional Interop Tools**: HTTP/3-capable `curl` (`ngtcp2` + `nghttp3` + OpenSSL 3.x, overridable via `FSUSBLOG_H3_CURL`) for live loopback HTTP/3 interop inside `fsusblog-test-native` (`http3.curl_interop`).

## 2. Build and Local Development Workflow

```sh
# Fast incremental native unit/loopback loop (disables ThinLTO)
python3 tools/test.py native

# Targeted single-domain or single-case run
python3 tools/test.py native --filter 'http2.*'
python3 tools/test.py pg-int --tier full --filter 'pg.query_scheduler'
python3 tools/test.py e2e --filter test_06_v1_moderation_zk

# Full local fast gate (static + native + pg-int + e2e)
python3 tools/test.py fast

# Clean -O3 ThinLTO CI gate (matches GitHub Actions)
python3 tools/test.py ci --clean

# Full regression gate (includes concurrency, fault-injection & 1-slot contention suites)
python3 tools/test.py full --clean
```

For frontend development against a running local `fsusblog-server` (`127.0.0.1:5080`):

```sh
pnpm --dir web dev
```

## 3. Core Engineering Conventions

- **Zero C/C++ External Runtime Dependencies**: All server, CLI, and plugin worker functionality lives in pure C++23 Named Modules (`src/**/*.cppm`, `src/**/*.cpp`) importing `std` and OS syscalls only. Keep the module graph strictly acyclic (enforced by `tools/build.py`).
- **Release-Candidate Schema Evolution**: Treat `sql/01..05*.sql` (and `sql/optional/*.sql`) as release-candidate frozen contracts; evaluate backwards compatibility and rehearse upgrades via `python3 tools/ops-rehearse-v2-upgrade.py`, then run `python3 tools/embed_resources.py` so `src/base/resources.cppm`/`.cpp` stay synchronized. Do not hand-edit `src/base/resources.cppm` or `src/base/resources.cpp`.
- **Wire Protocol Codegen**: Edit `contracts/wire.schema.json` and run `python3 tools/generate_wire.py` to regenerate `src/wire/wire_generated.cppm`. Keep `web/contracts/wire-*.generated.ts` and `web/contracts/wire.generated.ts` aligned for frontend contract changes.
- **Compiler Warnings Are Errors in Review**: Keep `-Wall -Wextra -Wpedantic` clean across Clang 19/20 on Linux x86_64, Linux ARM64, and local macOS builds.
- **Documentation Parity**: Synchronize active English documentation under `docs/` whenever adding or changing `FSUSBLOG_*` environment variables, C++23 modules, CLI commands, SQL files, HTTP/AEDS routes, or security semantics, and run `python3 tools/check-docs.py`. Never commit `.DS_Store` or chronological benchmark logs into active docs.

## 4. Risk-Tiered Verification Matrix

| Scope of Change | Required Local Checks |
| --- | --- |
| C++23 core, transport, storage, or server domains | `python3 tools/test.py ci --clean` |
| Wire protocol (`contracts/wire.schema.json`) | `python3 tools/generate_wire.py` + `python3 tools/test.py ci --clean`; keep `web/contracts/` synchronized |
| Embedded SQL/JSON/Unicode assets | `python3 tools/embed_resources.py` + `python3 tools/test.py ci --clean` |
| Concurrency, HTTP/2, HTTP/3, PG scheduling | `python3 tools/test.py full --clean` + relevant suites in `python3 tools/test.py bench` |
| Web frontend (`web/`) | `python3 tools/test.py web` + browser verification per [Web Validation](docs/web-validation.md) |
| Documentation, config, CI, or governance tools | `python3 tools/test.py static` |

## 5. Branch, Commit, and Pull Request Workflow

1. Create a task-scoped branch from up-to-date `origin/main` (`feat/...`, `fix/...`, `docs/...`, `chore/...`).
2. Keep commits small, focused, and atomic; stage only files belonging to the task.
3. Open a Pull Request targeting `main` and wait for all required CI jobs (`static`, `web`, `linux-x86_64`, `linux-arm64`) to pass before merging.
