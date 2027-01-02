"""Fresh Chromium contexts served by the corresponding revision's production bundle."""
from __future__ import annotations

import contextlib
import hashlib
import json
import pathlib
import select
import subprocess

from tests.bench.bench_http_arrivals import Request
from tests.bench.comparison_build import digest, source_tree
from tests.e2e.base import E2EStack


@contextlib.contextmanager
def web_build(sha: str):
    with source_tree(sha) as root:
        web = root / "web"
        for command in (["pnpm", "install", "--offline", "--frozen-lockfile"], ["pnpm", "build"]):
            subprocess.run(command, cwd=web, check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        dist = web / "dist"
        if not (dist / "index.html").is_file():
            raise FileNotFoundError("Missing web/dist/index.html")
        checksum = hashlib.sha256()
        for path in sorted(dist.rglob("*")):
            if path.is_file():
                checksum.update(str(path.relative_to(dist)).encode() + b"\x00" + digest(path).encode())
        yield web, dict(bundle_sha256=checksum.hexdigest(), lock_sha256=digest(web / "pnpm-lock.yaml"),
                        node=subprocess.check_output(["node", "--version"], text=True).strip(),
                        pnpm=subprocess.check_output(["pnpm", "--version"], text=True, cwd=web).strip())


@contextlib.contextmanager
def browser(stack: E2EStack, web: pathlib.Path, timeout: float):
    article, _ = stack.ensure_articles()
    script = pathlib.Path(__file__).with_name("navigate.mjs")
    proc = subprocess.Popen(["node", script, str(stack.http_port), str(article), str(round(timeout * 1000))],
                            cwd=web, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                            stderr=subprocess.DEVNULL, text=True)

    def reply(seconds):
        if not select.select([proc.stdout], [], [], seconds)[0]:
            proc.kill()
            raise TimeoutError("Chromium driver timed out")
        line = proc.stdout.readline()
        if not line:
            raise RuntimeError("Playwright Chromium driver exited")
        return json.loads(line)

    def navigate(_):
        proc.stdin.write("navigate\n")
        proc.stdin.flush()
        result = reply(2 * timeout + 5)
        if result.get("timeout"):
            raise TimeoutError
        if result.get("invalid"):
            raise ValueError("Article did not render")
        return result["status"], result["bytes"]

    try:
        version = reply(30)["version"]
        yield [Request("navigation", f"/article/{article}", action=navigate)], dict(chromium=version, skipped=[])
    finally:
        proc.stdin.close()
        try:
            proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait()
        proc.stdout.close()
