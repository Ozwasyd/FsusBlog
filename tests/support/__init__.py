"""Shared standard-library test infrastructure for FsusBlogV3."""
from __future__ import annotations

import pathlib

REPO_ROOT = pathlib.Path(__file__).resolve().parent.parent.parent
BUILD_DIR = REPO_ROOT / "build"
BIN_DIR = BUILD_DIR / "bin"
