#!/usr/bin/env python3
"""Obtain and verify an RFC 3161 receipt for an offline daily checkpoint."""

import argparse
from datetime import datetime, timezone
import hashlib
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile
from urllib.parse import urlsplit


MAX_CHECKPOINT_SIZE = 2 * 1024 * 1024


def verify(receipt: Path, mode: str, source: Path, trust: list[str]) -> None:
    subprocess.run(["openssl", "ts", "-verify", "-in", str(receipt), mode, str(source), *trust],
                   check=True, timeout=20)


def archive_checkpoint(checkpoint: Path, raw: bytes, url: str, trust: list[str]) -> Path:
    data = json.loads(raw)
    if (not isinstance(data, dict) or data.get("version") != 3
            or data.get("kind") not in ("checkpoint-daily", "checkpoint-daily-auto")
            or not re.fullmatch(r"[0-9a-f]{96}", str(data.get("merkleRootSha384", "")))
            or not re.fullmatch(r"daily-\d{4}-\d{2}-\d{2}\.json", checkpoint.name)
            or checkpoint.name != f"daily-{data.get('day')}.json"):
        raise ValueError("expected a V3 daily publication checkpoint")
    digest = hashlib.sha384(raw).hexdigest()
    snapshot = checkpoint.with_name(f"{checkpoint.stem}.{digest}.json")
    receipt = snapshot.with_suffix(".tsr")
    if receipt.exists():
        if snapshot.read_bytes() != raw:
            raise ValueError("the archived checkpoint does not match its receipt path")
        verify(receipt, "-data", snapshot, trust)
        return receipt

    with tempfile.TemporaryDirectory(prefix=".checkpoint-tsa-", dir=checkpoint.parent) as directory:
        work = Path(directory)
        original, query, result = (work / name for name in ("checkpoint.json", "request.tsq", "response.tsr"))
        original.write_bytes(raw)
        subprocess.run(["openssl", "ts", "-query", "-data", str(original), "-sha384", "-cert", "-out", str(query)],
                       check=True, timeout=20)
        subprocess.run(["curl", "--proto", "=https", "--fail", "--silent", "--show-error",
                        "--connect-timeout", "5", "--max-time", "20", "--max-filesize", "1048576",
                        "--header", "Content-Type: application/timestamp-query", "--data-binary", f"@{query}",
                        "--output", str(result), "--url", url], check=True, timeout=25)
        verify(result, "-queryfile", query, trust)
        try:
            os.link(original, snapshot)
        except FileExistsError:
            if snapshot.read_bytes() != raw:
                raise ValueError("the archived checkpoint does not match its receipt path")
        try:
            os.link(result, receipt)
        except FileExistsError:
            verify(receipt, "-data", snapshot, trust)
    return receipt


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("checkpoint", nargs="?", type=Path, help="Daily JSON file (default: today's checkpoint)")
    args = parser.parse_args()
    archive_dir = os.environ.get("FSUSBLOG_CHECKPOINT_ARCHIVE_PATH") or str(
        Path(os.environ.get("FSUSBLOG_DATA_DIR", "data")) / "checkpoints")
    today = datetime.now(timezone.utc).date().isoformat()
    checkpoint = args.checkpoint or Path(archive_dir) / f"daily-{today}.json"
    try:
        with checkpoint.open("rb") as source:
            raw = source.read(MAX_CHECKPOINT_SIZE + 1)
    except FileNotFoundError:
        if args.checkpoint is not None:
            parser.error(f"checkpoint not found: {checkpoint}")
        print(f"No daily checkpoint for {today}")
        return 0
    except OSError as error:
        parser.error(str(error))
    if len(raw) > MAX_CHECKPOINT_SIZE:
        parser.error("checkpoint exceeds 2 MiB")

    url = os.environ.get("FSUSBLOG_CHECKPOINT_TSA_URL", "")
    ca = os.environ.get("FSUSBLOG_CHECKPOINT_TSA_CA_FILE", "")
    chain = os.environ.get("FSUSBLOG_CHECKPOINT_TSA_CHAIN_FILE", "")
    try:
        endpoint = urlsplit(url)
        if endpoint.scheme != "https" or not endpoint.hostname or endpoint.username is not None or not ca:
            raise ValueError("set an HTTPS FSUSBLOG_CHECKPOINT_TSA_URL and FSUSBLOG_CHECKPOINT_TSA_CA_FILE")
        trust = ["-CAfile", ca]
        if chain:
            trust.extend(["-untrusted", chain])
        print(archive_checkpoint(checkpoint, raw, url, trust))
    except subprocess.CalledProcessError as error:
        print(f"Checkpoint anchoring failed: {error.cmd[0]} exited with {error.returncode}", file=sys.stderr)
        return 1
    except subprocess.TimeoutExpired as error:
        print(f"Checkpoint anchoring failed: {error.cmd[0]} timed out", file=sys.stderr)
        return 1
    except (ValueError, OSError) as error:
        print(f"Checkpoint anchoring failed: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
