"""Binary resolution, freshness checks, and build invocation helpers."""
from __future__ import annotations

import pathlib
import subprocess
import sys
from typing import Iterable

from . import BIN_DIR, REPO_ROOT


def bin_path(name: str) -> pathlib.Path:
    return BIN_DIR / name


def newest_mtime(paths: Iterable[pathlib.Path]) -> float:
    newest = 0.0
    for root in paths:
        if not root.exists():
            continue
        if root.is_file():
            newest = max(newest, root.stat().st_mtime)
            continue
        for p in root.rglob("*"):
            if p.is_file() and p.suffix in {".cpp", ".cppm", ".sql", ".json"}:
                newest = max(newest, p.stat().st_mtime)
    return newest


def find_stale_binaries(names: Iterable[str], source_roots: Iterable[pathlib.Path] | None = None) -> list[str]:
    roots = list(source_roots) if source_roots is not None else [REPO_ROOT / "src"]
    src_mtime = newest_mtime(roots)
    stale: list[str] = []
    for name in names:
        p = bin_path(name)
        if not p.exists() or p.stat().st_mtime < src_mtime:
            stale.append(name)
    return stale


def build_targets(
    targets: list[str],
    *,
    clean: bool = False,
    no_lto: bool = False,
    portable: bool = False,
    jobs: int | None = None,
) -> None:
    cmd = [sys.executable, str(REPO_ROOT / "tools" / "build.py")]
    if clean:
        cmd.append("--clean")
    if no_lto:
        cmd.append("--no-lto")
    if portable:
        cmd.append("--portable")
    if jobs is not None:
        cmd.extend(["-j", str(jobs)])
    if targets:
        cmd.extend(["--targets", ",".join(targets)])
    res = subprocess.run(cmd, cwd=str(REPO_ROOT))
    if res.returncode != 0:
        raise RuntimeError(f"Build failed for targets={targets} (rc={res.returncode})")


def ensure_binaries(
    names: list[str],
    *,
    targets: list[str],
    no_build: bool = False,
    clean: bool = False,
    no_lto: bool = False,
    jobs: int | None = None,
    source_roots: Iterable[pathlib.Path] | None = None,
) -> dict[str, pathlib.Path]:
    if no_build:
        missing = [n for n in names if not bin_path(n).exists()]
        if missing:
            raise FileNotFoundError(
                f"Required binaries missing under {BIN_DIR} with --no-build: {', '.join(missing)}"
            )
    elif clean or find_stale_binaries(names, source_roots=source_roots):
        build_targets(targets, clean=clean, no_lto=no_lto, jobs=jobs)
    return {n: bin_path(n) for n in names}
