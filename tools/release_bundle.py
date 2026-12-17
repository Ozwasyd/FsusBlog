#!/usr/bin/env python3
"""Package the production build from a clean, verified release checkout."""

from __future__ import annotations

import argparse
import gzip
import hashlib
import io
import json
import pathlib
import platform
import re
import stat
import subprocess
import sys
import tarfile


BINARIES = ("fsusblog-server", "fsusblog-cli", "fsusblog-plugin-worker")
PLATFORMS = {("Linux", "x86_64"): "linux-x86_64", ("Linux", "aarch64"): "linux-arm64",
             ("Darwin", "arm64"): "macos-arm64"}

def require_portable_build(root: pathlib.Path, target: str) -> None:
    flags = (root / "build/flags.stamp").read_text(encoding="utf-8").split()
    machine_flags = {flag for flag in flags if flag.startswith("-m")}
    if target == "linux-x86_64":
        baseline = machine_flags == {"-march=x86-64", "-msse4.2", "-maes", "-mpclmul"}
    else:
        baseline = machine_flags == {"-march=armv8-a+crc+crypto"}
    if not baseline or "-flto=thin" not in flags:
        raise ValueError("release packages require a portable ThinLTO build from tools/ops-verify-release.sh")


def payload(root: pathlib.Path) -> dict[str, tuple[bytes, int]]:
    files: dict[str, tuple[bytes, int]] = {}

    def add(source: str, destination: str, mode: int = 0o644) -> None:
        path = root / source
        source_mode = path.lstat().st_mode
        if not stat.S_ISREG(source_mode) or (mode == 0o755 and not source_mode & stat.S_IXUSR):
            raise ValueError(f"Invalid release payload file: {source}")
        files[destination] = path.read_bytes(), mode

    for name in BINARIES:
        add(f"build/bin/{name}", f"bin/{name}", 0o755)
    for name in (
        "LICENSE", "CHANGELOG.md", "data/pdf-render.py", "data/linux-pdf-fonts.conf",
        "deploy/README.md", "deploy/Caddyfile", "deploy/Caddyfile.admin", "deploy/nginx.conf.example",
        "deploy/fsusblog-daily-checkpoint.service", "deploy/fsusblog-daily-checkpoint.timer",
        "deploy/fsusblog-daily-checkpoint.service.d/20-rfc3161.conf", "tools/ops-anchor-checkpoint.py",
    ):
        add(name, name)
    tracked_docs = subprocess.check_output(["git", "ls-files", "-z", "docs"], cwd=root).split(b"\0")
    for entry in filter(None, tracked_docs):
        name = entry.decode("utf-8")
        add(name, name)
    for path in (root / "web/dist").rglob("*"):
        if path.is_symlink():
            raise ValueError(f"Unexpected symlink in release payload: {path.relative_to(root)}")
        if path.is_dir() or path.name == ".DS_Store":
            continue
        name = path.relative_to(root).as_posix()
        add(name, name)
    for name in ("web/dist/index.html", "web/dist/sfc/public-article/manifest.json"):
        if name not in files or not files[name][0]:
            raise ValueError(f"Missing required release payload: {name}")
    for name in ("tools/ops-backup.sh", "tools/ops-zero-downtime-switch.sh", "tools/ops-upgrade-v1-to-v3.py"):
        add(name, name, 0o755)
    return files


def write_bundle(output: pathlib.Path, version: str, target: str, revision: str, timestamp: int,
                 files: dict[str, tuple[bytes, int]]) -> pathlib.Path:
    name = f"fsusblog-{version}-{target}"
    manifest = {
        "version": version,
        "platform": target,
        "revision": revision,
        "files": {path: hashlib.sha384(data).hexdigest() for path, (data, _) in files.items()},
    }
    manifest_bytes = (json.dumps(manifest, indent=2, sort_keys=True) + "\n").encode("utf-8")
    output.mkdir(parents=True, exist_ok=True)
    archive_path = output / f"{name}.tar.gz"
    with archive_path.open("wb") as raw:
        with gzip.GzipFile(filename="", mode="wb", fileobj=raw, mtime=0) as compressed:
            with tarfile.open(fileobj=compressed, mode="w|", format=tarfile.GNU_FORMAT) as archive:
                for path, (data, mode) in sorted({**files, "RELEASE.json": (manifest_bytes, 0o644)}.items()):
                    entry = tarfile.TarInfo(f"{name}/{path}")
                    entry.size = len(data)
                    entry.mode = mode
                    entry.mtime = timestamp
                    archive.addfile(entry, io.BytesIO(data))
    digest = hashlib.sha384(archive_path.read_bytes()).hexdigest()
    (output / f"{archive_path.name}.sha384").write_text(f"{digest}  {archive_path.name}\n", encoding="ascii")
    return archive_path


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--version", required=True, help="Release tag, e.g. v1.0.0")
    parser.add_argument("--revision", required=True, help="Expected 40-character source commit SHA")
    parser.add_argument("--output-dir", type=pathlib.Path, required=True)
    args = parser.parse_args()
    if not re.fullmatch(r"v(?:0|[1-9][0-9]*)(?:\.(?:0|[1-9][0-9]*)){2}", args.version):
        parser.error("--version must be a v-prefixed stable SemVer")
    if not re.fullmatch(r"[0-9a-f]{40}", args.revision):
        parser.error("--revision must be a full lowercase Git SHA")
    target = PLATFORMS.get((platform.system(), platform.machine()))
    if target is None:
        parser.error("unsupported release platform")
    root = pathlib.Path(__file__).resolve().parent.parent
    revision, timestamp = subprocess.check_output(
        ["git", "show", "-s", "--format=%H %ct", "HEAD"], cwd=root, text=True,
    ).split()
    if revision != args.revision or subprocess.check_output(["git", "status", "--porcelain"], cwd=root):
        parser.error("the checkout must be clean and at the requested revision")
    try:
        require_portable_build(root, target)
        print(write_bundle(args.output_dir, args.version, target, revision, int(timestamp), payload(root)))
    except (OSError, ValueError) as error:
        print(f"Release packaging failed: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
