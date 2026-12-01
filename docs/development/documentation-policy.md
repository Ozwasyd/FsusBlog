# Documentation Architecture and Writing Policy

> **Role**: Documentation governance policy
> **Audience**: Maintainers, contributors, and automated agents
> **Authority**: Enforced mechanically by `python3 tools/check-docs.py`; whenever documentation conflicts with implementation, the source code, `sql/01..05*.sql`, and `contracts/wire.schema.json` take precedence.

Every active document fulfills one clear role. Never mix active behavioral contracts with chronological microbenchmark logs, one-off test transcripts, or historical migration scratchpads.

## 1. Three-Tier Authority Structure

Authority decreases strictly from Tier 1 to Tier 3; lower tiers may explain or navigate higher tiers but must never redefine or contradict them:

| Tier | Role | Canonical Paths | Writing Posture |
| --- | --- | --- | --- |
| 1 | Contracts & Technical References | `docs/protocol.md`, `docs/publication-lease.md`, `docs/architecture/`, `docs/reference/`, `docs/product/` | Authoritative current behavior, wire formats, configuration, schema, routes, and fail-closed security boundaries |
| 2 | Deployment, Operations & Development Guides | `README.md`, `AGENTS.md`, `deploy/README.md`, `docs/migration.md`, `docs/fsusui.md`, `docs/web-validation.md`, `docs/development/`, `CONTRIBUTING.md`, `SECURITY.md` | Task-oriented guides for operators, DBAs, and contributors |
| 3 | Release Governance & Change History | `docs/releases/`, `CHANGELOG.md` | Honest release readiness status, remaining exit gates, and notable changes |

## 2. Language and Terminology Convention

- **All repository documentation is written in English**: Covers `README.md`, `AGENTS.md`, `SECURITY.md`, `CONTRIBUTING.md`, `CHANGELOG.md`, `LICENSE`, `deploy/README.md`, and `docs/**`. Maintaining a single canonical language avoids translation drift.
- **Exact identifiers**: Always preserve exact C++23 module names (`fsus.*`), file paths, `FSUSBLOG_*` environment variables, CLI commands, HTTP/WS routes, `X-Fsus-*` headers, and SQL table/column names verbatim in backticks.

## 3. Directory Hygiene & Anti-Sprawl Rules

- **Stable `docs/` root allowlist**: Only 6 top-level files are permitted under `docs/`: `index.md`, `protocol.md`, `migration.md`, `publication-lease.md`, `fsusui.md`, and `web-validation.md`. Place every new document inside `docs/architecture/`, `docs/reference/`, `docs/product/`, `docs/development/`, or `docs/releases/`, and register it in [`docs/index.md`](../index.md).
- **No links to gitignored build/evidence directories**: Never link `artifacts/` or `build/` paths from tracked Markdown files; point verification instructions to real executable commands and scripts under `tools/` or `tests/`.
- **No chronological optimization or test diaries**: Keep active architecture and product documents focused on current design and verification entry points; historical optimization iterations are preserved by Git history.
- **No `.DS_Store`**: Never track `.DS_Store` files in Git.

## 4. Standard Document Format

Every active document under `docs/` (plus `SECURITY.md`, `CONTRIBUTING.md`, `CHANGELOG.md`, and `deploy/README.md`) opens directly below its H1 heading with a 3-line metadata header:

```markdown
> **Role**: Architecture specification / Technical reference / Functional contract / Operations guide
> **Audience**: Target readers
> **Authority**: Authoritative source files, SQL schemas, or contract JSON paths
```

Functional contract documents under `docs/product/` follow a consistent 5-section structure:

1. **Scope & Boundaries**: Supported functionality and explicit non-goals.
2. **Prerequisites & Configuration**: Required tables, `FSUSBLOG_*` switches, roles, and origins.
3. **Behavior Contract**: Routes, AEDS frames, quotas, algorithms, and state machines.
4. **Security & Privacy Boundaries**: Authentication, isolation, caching, and fail-closed guarantees.
5. **Verification Entry Points**: Executable commands under `tools/` and `tests/`.

## 5. Automated Documentation Gate (`tools/check-docs.py`)

Run after any edit to documentation, environment variables, C++23 modules, CLI commands, or SQL schemas:

```sh
python3 tools/check-docs.py
```

The zero-dependency Python checker enforces **10** hard invariants:

1. Zero broken relative Markdown links across all active documents (ignoring fenced code blocks and inline code).
2. Zero Markdown links targeting gitignored `artifacts/` or `build/` directories.
3. Strict `docs/` root-file allowlist (no unauthorized root `docs/*.md`).
4. Zero Git-tracked `.DS_Store` files.
5. 100% [`docs/index.md`](../index.md) coverage—no orphaned files under `docs/`.
6. Standard 3-line metadata header (`Role`, `Audience`, `Authority`) on every active document under `docs/`.
7. 100% runtime `FSUSBLOG_*` environment variable parity between `src/` and [`docs/reference/configuration.md`](../reference/configuration.md).
8. 100% C++23 `export module fsus.*` module parity between `src/**/*.cppm` and [`docs/architecture/modules-and-build.md`](../architecture/modules-and-build.md).
9. 100% top-level `fsusblog-cli` command parity between `src/cli_worker/cli_operations.cpp` and [`docs/reference/cli.md`](../reference/cli.md).
10. 100% SQL file and table-name parity between `sql/**/*.sql` and [`docs/reference/schema.md`](../reference/schema.md).
