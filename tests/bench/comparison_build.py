"""Build trusted commits from the local Git object store, independent of checkout state."""
from __future__ import annotations

import contextlib
import hashlib
import json
import pathlib
import re
import subprocess
import sys
import tarfile
import tempfile

from tests.support import BUILD_DIR, REPO_ROOT
from tools.build import compiler_signature, find_clang_and_std


def revision(value: str) -> str:
    if not re.fullmatch("[0-9a-f]{40}", value):
        raise ValueError("Expected a full lowercase commit SHA.")
    resolved = subprocess.check_output(
        ["git", "rev-parse", "--verify", value + "^{commit}"], cwd=REPO_ROOT, text=True,
    ).strip()
    if resolved != value:
        raise ValueError("Expected an exact commit, not a tag.")
    return resolved


def digest(path: pathlib.Path) -> str:
    with path.open("rb") as stream:
        checksum = hashlib.sha256()
        for chunk in iter(lambda: stream.read(1024 * 1024), b""):
            checksum.update(chunk)
        return checksum.hexdigest()


@contextlib.contextmanager
def source_tree(sha: str):
    BUILD_DIR.mkdir(exist_ok=True)
    with tempfile.TemporaryDirectory(dir=BUILD_DIR) as directory:
        root = pathlib.Path(directory)
        archive = root / "source.tar"
        subprocess.run(["git", "archive", "--output", archive, sha], cwd=REPO_ROOT, check=True)
        with tarfile.open(archive) as files:
            files.extractall(root, filter="data")
        yield root


def native_build(sha: str, jobs: int) -> tuple[pathlib.Path, dict]:
    """Reuse only a complete local build with matching compiler, flags and file digests."""
    cache = BUILD_DIR / "compare" / sha
    manifest = cache / "manifest.json"
    names = ("fsusblog-server", "fsusblog-cli", "fsusblog-plugin-worker")
    clang, std, lib = find_clang_and_std()
    if not manifest.exists():
        with source_tree(sha) as root:
            cmd = ["tools/build.py", "--targets", "prod", "-j", str(jobs)]
            # Clang -### includes the working directory in the build signature.
            subprocess.run([sys.executable, root / cmd[0], *cmd[1:]], check=True)
            flags, _, _, _, target = (root / "build/flags.stamp").read_text().splitlines()
            binaries = root / "build/bin"
            info = dict(sha=sha, command=cmd, flags=flags, target=target,
                        compiler=subprocess.check_output([clang, "--version"], text=True).splitlines()[0],
                        sha256={name: digest(binaries / name) for name in names})
            (binaries / "manifest.json").write_text(json.dumps(info))
            cache.parent.mkdir(exist_ok=True)
            binaries.rename(cache)
    info = json.loads(manifest.read_text())
    signature = compiler_signature(clang, info["flags"].split(), std, lib).splitlines()[-1]
    if (info["sha"] != sha or signature != info["target"]
            or info["sha256"] != {name: digest(cache / name) for name in names}):
        raise ValueError(f"Stale or modified build at {cache}. Use a fresh build directory.")
    return cache, info
