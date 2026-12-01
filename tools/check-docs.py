#!/usr/bin/env python3
"""Verify FsusBlogV3 documentation integrity, link health, metadata headers, and code/config/module/CLI/schema parity."""

from __future__ import annotations

import pathlib
import re
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent

ALLOWED_DOCS_ROOT_FILES = {
    "index.md",
    "protocol.md",
    "migration.md",
    "publication-lease.md",
    "fsusui.md",
    "web-validation.md",
}

TOP_LEVEL_ACTIVE_DOCS = [
    "README.md",
    "AGENTS.md",
    "SECURITY.md",
    "CONTRIBUTING.md",
    "CHANGELOG.md",
    "deploy/README.md",
]

METADATA_EXEMPT_DOCS = {
    "README.md",
    "AGENTS.md",
}

FORBIDDEN_LINK_ROOTS = ("artifacts", "build")

MD_LINK_RE = re.compile(r"!?\[([^\]]*)\]\(([^)\s]+)(?:\s+\"[^\"]*\")?\)")
REF_DEF_RE = re.compile(r"^\s*\[([^\]]+)\]:\s*(\S+)", re.MULTILINE)
FENCE_RE = re.compile(r"^\s*(```|~~~)")
QUOTED_ENV_RE = re.compile(r'"(FSUSBLOG_[A-Z0-9_]*[A-Z0-9])"')
DOC_ENV_RE = re.compile(r"\bFSUSBLOG_[A-Z0-9_]*[A-Z0-9]\b")
EXPORT_MODULE_RE = re.compile(r"^\s*export\s+module\s+(fsus\.[A-Za-z0-9_.]+)\s*;", re.MULTILINE)
CLI_CMD_RE = re.compile(r'if\s*\(\s*cmd\s*==\s*"([a-z0-9-]+)"')
SQL_TABLE_RE = re.compile(r"CREATE\s+TABLE\s+(?:IF\s+NOT\s+EXISTS\s+)?(?:public\.)?([a-z0-9_]+)", re.IGNORECASE)


def strip_code_blocks_and_inline_code(text: str) -> str:
    """Replace fenced code blocks and inline code spans with blanks while preserving line numbers."""
    out_lines: list[str] = []
    fence_marker: str | None = None
    for line in text.splitlines():
        match = FENCE_RE.match(line)
        if match and (fence_marker is None or match[1] == fence_marker):
            fence_marker = match[1] if fence_marker is None else None
            out_lines.append("")
        else:
            out_lines.append("" if fence_marker else re.sub(r"`[^`]*`", "", line))
    return "\n".join(out_lines)


def git_ls_files(*paths: str) -> list[str]:
    cmd = ["git", "-C", str(ROOT), "ls-files", "--", *paths]
    out = subprocess.check_output(cmd, text=True)
    return [line for line in out.splitlines() if line]


def iter_active_docs() -> list[pathlib.Path]:
    docs: list[pathlib.Path] = []
    for rel in TOP_LEVEL_ACTIVE_DOCS:
        p = ROOT / rel
        if p.exists():
            docs.append(p)
    docs_root = ROOT / "docs"
    if docs_root.exists():
        for p in sorted(docs_root.rglob("*.md")):
            docs.append(p)
    return docs


def check_links(active_docs: list[pathlib.Path]) -> list[str]:
    errors: list[str] = []
    for doc in active_docs:
        rel_doc = doc.relative_to(ROOT).as_posix()
        raw = doc.read_text(encoding="utf-8")
        cleaned = strip_code_blocks_and_inline_code(raw)
        targets: list[tuple[int, str]] = []
        for idx, line in enumerate(cleaned.splitlines(), start=1):
            for m in MD_LINK_RE.finditer(line):
                targets.append((idx, m.group(2).strip()))
            ref = REF_DEF_RE.match(line)
            if ref:
                targets.append((idx, ref.group(2).strip()))

        for lineno, raw_target in targets:
            target = raw_target.strip("<>").split("#", 1)[0].split("?", 1)[0]
            if not target or target.startswith(("http://", "https://", "mailto:", "tel:")):
                continue
            norm = target.replace("\\", "/")
            forbidden_hit = False
            for bad in FORBIDDEN_LINK_ROOTS:
                if norm == bad or norm.startswith(f"{bad}/") or f"/{bad}/" in norm or norm.endswith(f"/{bad}"):
                    errors.append(f"{rel_doc}:{lineno}: forbidden link to gitignored {bad}/: {raw_target}")
                    forbidden_hit = True
                    break
            if forbidden_hit:
                continue
            resolved = (doc.parent / target).resolve()
            try:
                resolved.relative_to(ROOT)
            except ValueError:
                errors.append(f"{rel_doc}:{lineno}: relative link escapes repository root: {raw_target}")
                continue
            if not resolved.exists():
                errors.append(f"{rel_doc}:{lineno}: broken relative link: {raw_target}")
    return errors


def check_docs_root_hygiene() -> list[str]:
    errors: list[str] = []
    docs_root = ROOT / "docs"
    if not docs_root.exists():
        return ["docs/: missing documentation root directory"]
    for p in sorted(docs_root.iterdir()):
        if p.is_file() and p.suffix == ".md":
            if p.name not in ALLOWED_DOCS_ROOT_FILES:
                errors.append(
                    f"docs/{p.name}: unexpected root-level docs/*.md; place under docs/architecture, "
                    "docs/reference, docs/product, docs/development, or docs/releases"
                )
    return errors


def check_tracked_ds_store() -> list[str]:
    tracked = [p for p in git_ls_files() if pathlib.PurePosixPath(p).name == ".DS_Store"]
    return [f"{p}: .DS_Store must not be tracked in Git" for p in tracked]


def check_index_coverage(active_docs: list[pathlib.Path]) -> list[str]:
    index_doc = ROOT / "docs/index.md"
    if not index_doc.exists():
        return ["docs/index.md: missing central documentation index"]
    cleaned = strip_code_blocks_and_inline_code(index_doc.read_text(encoding="utf-8"))
    indexed: set[pathlib.Path] = set()
    for m in MD_LINK_RE.finditer(cleaned):
        raw = m.group(2).strip().strip("<>").split("#", 1)[0].split("?", 1)[0]
        if not raw or raw.startswith(("http://", "https://", "mailto:", "tel:")):
            continue
        indexed.add((index_doc.parent / raw).resolve())

    errors: list[str] = []
    for doc in active_docs:
        rel = doc.relative_to(ROOT).as_posix()
        if not rel.startswith("docs/") or rel == "docs/index.md":
            continue
        if doc.resolve() not in indexed:
            errors.append(f"docs/index.md: missing link to active document: {rel}")
    return errors


def check_metadata_headers(active_docs: list[pathlib.Path]) -> list[str]:
    errors: list[str] = []
    required_prefixes = ("> **Role**:", "> **Audience**:", "> **Authority**:")
    for doc in active_docs:
        rel = doc.relative_to(ROOT).as_posix()
        if rel in METADATA_EXEMPT_DOCS:
            continue
        head_lines = doc.read_text(encoding="utf-8").splitlines()[:15]
        for prefix in required_prefixes:
            if not any(line.startswith(prefix) for line in head_lines):
                errors.append(f"{rel}: missing standard metadata header line starting with '{prefix}'")
    return errors


def check_config_parity() -> tuple[list[str], int]:
    config_doc = ROOT / "docs/reference/configuration.md"
    if not config_doc.exists():
        return ["docs/reference/configuration.md: missing configuration reference"], 0
    code_vars: set[str] = set()
    for p in sorted((ROOT / "src").rglob("*")):
        if not p.is_file() or p.suffix not in {".cpp", ".cppm"}:
            continue
        text = p.read_text(encoding="utf-8", errors="ignore")
        code_vars.update(QUOTED_ENV_RE.findall(text))
    doc_vars = set(DOC_ENV_RE.findall(config_doc.read_text(encoding="utf-8")))
    missing = sorted(code_vars - doc_vars)
    errors = [
        f"docs/reference/configuration.md: missing runtime environment variable from src/: {var}"
        for var in missing
    ]
    return errors, len(code_vars)


def check_module_parity() -> tuple[list[str], int]:
    mod_doc = ROOT / "docs/architecture/modules-and-build.md"
    if not mod_doc.exists():
        return ["docs/architecture/modules-and-build.md: missing C++23 module reference"], 0
    code_modules: set[str] = set()
    for p in sorted((ROOT / "src").rglob("*.cppm")):
        m = EXPORT_MODULE_RE.search(p.read_text(encoding="utf-8", errors="ignore"))
        if m:
            code_modules.add(m.group(1))
    doc_text = mod_doc.read_text(encoding="utf-8")
    missing = sorted(mod for mod in code_modules if f"`{mod}`" not in doc_text)
    errors = [
        f"docs/architecture/modules-and-build.md: missing C++23 named module from src/: {mod}"
        for mod in missing
    ]
    return errors, len(code_modules)


def check_cli_parity() -> tuple[list[str], int]:
    cli_doc = ROOT / "docs/reference/cli.md"
    cli_src = ROOT / "src/cli_worker/cli_operations.cpp"
    if not cli_doc.exists():
        return ["docs/reference/cli.md: missing CLI reference"], 0
    if not cli_src.exists():
        return ["src/cli_worker/cli_operations.cpp: missing CLI command dispatcher"], 0
    cmds = sorted(set(CLI_CMD_RE.findall(cli_src.read_text(encoding="utf-8"))))
    doc_text = cli_doc.read_text(encoding="utf-8")
    missing = [cmd for cmd in cmds if f"`{cmd}`" not in doc_text]
    errors = [
        f"docs/reference/cli.md: missing top-level fsusblog-cli command: {cmd}"
        for cmd in missing
    ]
    return errors, len(cmds)


def check_schema_file_parity() -> tuple[list[str], int, int]:
    schema_doc = ROOT / "docs/reference/schema.md"
    if not schema_doc.exists():
        return ["docs/reference/schema.md: missing schema reference"], 0, 0
    sql_paths = sorted((ROOT / "sql").rglob("*.sql"))
    doc_text = schema_doc.read_text(encoding="utf-8")
    errors: list[str] = []
    tables: set[str] = set()
    for p in sql_paths:
        rel = p.relative_to(ROOT).as_posix()
        if rel not in doc_text:
            errors.append(f"docs/reference/schema.md: missing SQL file from sql/: {rel}")
        tables.update(SQL_TABLE_RE.findall(p.read_text(encoding="utf-8")))
    for tbl in sorted(tables):
        if f"`{tbl}`" not in doc_text:
            errors.append(f"docs/reference/schema.md: missing SQL table from sql/: {tbl}")
    return errors, len(sql_paths), len(tables)


def main() -> int:
    active_docs = iter_active_docs()
    errors: list[str] = []
    errors.extend(check_links(active_docs))
    errors.extend(check_docs_root_hygiene())
    errors.extend(check_tracked_ds_store())
    errors.extend(check_index_coverage(active_docs))
    errors.extend(check_metadata_headers(active_docs))

    cfg_errs, cfg_count = check_config_parity()
    mod_errs, mod_count = check_module_parity()
    cli_errs, cli_count = check_cli_parity()
    sql_errs, sql_count, tbl_count = check_schema_file_parity()
    errors.extend(cfg_errs)
    errors.extend(mod_errs)
    errors.extend(cli_errs)
    errors.extend(sql_errs)

    if errors:
        print(f"Documentation check failed with {len(errors)} issue(s):", file=sys.stderr)
        for err in errors:
            print(f"  - {err}", file=sys.stderr)
        return 1

    print(
        f"Documentation check passed: {len(active_docs)} active docs, "
        f"{cfg_count} env vars, {mod_count} C++23 modules, "
        f"{cli_count} CLI commands, {sql_count} SQL files ({tbl_count} tables) verified."
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
