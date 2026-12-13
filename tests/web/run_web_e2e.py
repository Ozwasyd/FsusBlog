#!/usr/bin/env python3
"""Run Playwright browser smoke tests against an isolated PG18 + fsusblog-server serving web/dist."""
from __future__ import annotations

import argparse
import base64
import json
import os
import pathlib
import struct
import subprocess
import sys
import uuid

REPO_ROOT = pathlib.Path(__file__).resolve().parent.parent.parent
if str(REPO_ROOT) not in sys.path:
    sys.path.insert(0, str(REPO_ROOT))

from tests.e2e.base import isolated_stack
from tests.support.aeds_client import aeds_text, decode_aeds, encode_aeds
from tests.support.binaries import ensure_binaries


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--no-build", action="store_true", help="Do not rebuild native binaries or Vite bundle")
    ap.add_argument("--junit", type=str, default=None, help="Optional JUnit XML output path")
    ap.add_argument("--project", action="append", default=[], help="Optional Playwright project filter(s)")
    ap.add_argument("--grep", help="Run tests matching this Playwright name expression")
    args = ap.parse_args()

    web_dir = REPO_ROOT / "web"
    dist_dir = web_dir / "dist"
    if not (dist_dir / "index.html").exists():
        if args.no_build:
            sys.stderr.write(f"Missing built frontend bundle at {dist_dir / 'index.html'}\n")
            return 1
        subprocess.run(["pnpm", "build"], cwd=str(web_dir), check=True)

    ensure_binaries(
        ["fsusblog-server", "fsusblog-cli", "fsusblog-plugin-worker"],
        targets=["prod"],
        no_build=args.no_build,
        no_lto=True,
        source_roots=[REPO_ROOT / "src"],
    )

    with isolated_stack(
        prefix="fsusv3_web_e2e_",
        hostname="localhost",
        extra_env={
            "FSUSBLOG_WEB_DIST_DIR": str(dist_dir.resolve()),
            "FSUSBLOG_PUBLIC_SEARCH_MODE": "server",
        },
    ) as s:
        # Use the regular authenticated authoring path for the long reading fixture.
        paragraph = "The archive preserves the published text and its references for the next reader. "
        s.art2_body += "\n" + "\n\n".join(
            f"Reading record {number}. " + (paragraph * 3).rstrip() for number in range(1, 513)
        ) + "\n\n## Closing references\n\nThe final published paragraph links to [the public archive](/archive)."
        art_id, long_id = s.ensure_articles()
        # Attach and publish real gallery media for the reader's coordinated manifest.
        s.ensure_media_attached()
        _, _, auth = s.ensure_admin()
        publish = (struct.pack("<iq", art_id, s.art_rev) + uuid.uuid4().bytes
                   + aeds_text(s.art_title) + aeds_text(s.art_body))
        status, _, _, response = s.req("POST", "/api/v2/authoring/publish.aeds", encode_aeds(32771, publish), auth)
        assert status == 200 and decode_aeds(response)[0] == 32770

        def publish_extra(title: str, body: str) -> int:
            save_pay = struct.pack("<iq", 0, 0) + uuid.uuid4().bytes + aeds_text(title) + aeds_text(body)
            st, _, _, raw = s.req("POST", "/api/v2/authoring/save.aeds", encode_aeds(32771, save_pay), auth)
            assert st == 200
            extra_id, extra_rev = struct.unpack_from("<iq", decode_aeds(raw)[1], 0)
            pub_pay = struct.pack("<iq", extra_id, extra_rev) + uuid.uuid4().bytes + aeds_text(title) + aeds_text(body)
            st, _, _, raw = s.req("POST", "/api/v2/authoring/publish.aeds", encode_aeds(32771, pub_pay), auth)
            assert st == 200 and decode_aeds(raw)[0] == 32770
            return extra_id

        math_id = publish_extra(
            "Inline and nested LaTeX reading fixture",
            "## Theorem $a^2 + b^2 = c^2$\n\n"
            "Inline dollar $E = mc^2$ and paren \\(\\alpha + \\beta = \\gamma\\) formulas stay inline.\n\n"
            "Nested emphasis: **$a_1 + a_2 = b_1$**, *$a * b$*, _$x_1 + x_2$_ and *\\(c * d\\)*.\n\n"
            "Nested link: [formula $f(x) = x[0] + \\frac{1}{2}$](/archive) and [paren \\(\\sqrt{2}\\)](/archive).\n\n"
            "Complex inline KaTeX: **$\\begin{pmatrix} 1 & 2 \\\\ 3 & 4 \\end{pmatrix}$** stays rendered.\n\n"
            "Literal currency prices $5 and $10 stay plain text.\n",
        )
        math_table_id = publish_extra(
            "Table inline LaTeX fixture",
            "| Expression | Norm |\n"
            "| --- | --- |\n"
            "| \\(\\frac{1}{2}\\) | $|x|$ |\n"
            "| **$a_1 + a_2$** | $x^2 + y^2$ |\n",
        )

        # Provision 3 distinct piecewise waveform backdrop sample articles (C^-1, C^0, C^2)
        compiled_samples = json.loads(
            subprocess.check_output(
                ["node", str((REPO_ROOT / "tests" / "web" / "compile-backdrop-samples.mjs").resolve())],
                cwd=str(REPO_ROOT),
                text=True,
            )
        )
        backdrop_samples: dict[str, dict[str, object]] = {}
        for sample in compiled_samples:
            title = sample["title"]
            body = sample["body"]
            source_json = sample["sourceJson"]
            baked_pack = base64.b64decode(sample["bakedBase64"])
            save_pay = struct.pack("<iq", 0, 0) + uuid.uuid4().bytes + aeds_text(title) + aeds_text(body)
            st, _, _, raw = s.req("POST", "/api/v2/authoring/save.aeds", encode_aeds(32771, save_pay), auth)
            assert st == 200
            sid, srev = struct.unpack_from("<iq", decode_aeds(raw)[1], 0)
            bd_pay = (
                struct.pack("<iq", sid, srev)
                + uuid.uuid4().bytes
                + struct.pack("<Bi", 1, 1)
                + aeds_text(source_json)
                + struct.pack("<i", len(baked_pack))
                + baked_pack
            )
            st, _, _, raw = s.req("POST", "/api/v2/authoring/draft/backdrop.aeds", encode_aeds(33088, bd_pay), auth)
            assert st == 200
            _, srev2 = struct.unpack_from("<iq", decode_aeds(raw)[1], 0)
            pub_pay = struct.pack("<iq", sid, srev2) + uuid.uuid4().bytes + aeds_text(title) + aeds_text(body)
            st, _, _, raw = s.req("POST", "/api/v2/authoring/publish.aeds", encode_aeds(32771, pub_pay), auth)
            assert st == 200 and decode_aeds(raw)[0] == 32770
            parsed_src = json.loads(source_json)
            backdrop_samples[sample["slug"]] = {
                "id": sid,
                "title": title,
                "tone": parsed_src["tone"],
                "mobileViewBox": " ".join(str(x) for x in parsed_src["mobileViewBox"]),
                "byteLength": sample["byteLength"],
            }

        env = os.environ.copy()
        env["FSUSBLOG_E2E_ORIGIN"] = s.origin
        env["FSUSBLOG_E2E_ARTICLE_ID"] = str(art_id)
        env["FSUSBLOG_E2E_LONG_ARTICLE_ID"] = str(long_id)
        env["FSUSBLOG_E2E_MATH_ARTICLE_ID"] = str(math_id)
        env["FSUSBLOG_E2E_MATH_TABLE_ARTICLE_ID"] = str(math_table_id)
        env["FSUSBLOG_E2E_ARTICLE_TITLE"] = s.art_title
        env["FSUSBLOG_E2E_BACKDROP_SAMPLES_JSON"] = json.dumps(backdrop_samples)
        # Each project and CI retry gets an unused one-time ticket for a separate principal.
        projects = ("desktop-light", "desktop-dark", "mobile-light", "mobile-dark")
        env["FSUSBLOG_E2E_ADMIN_TICKETS"] = json.dumps({
            project: [s.cli_json("admin-identity", "bootstrap", f"browser-{index}-{attempt}")["ticket"]
                      for attempt in range(2)]
            for index, project in enumerate(projects)
        })
        env["FSUSBLOG_E2E_BACKDROP_ADMIN_TICKETS"] = json.dumps({
            project: [s.cli_json("admin-identity", "bootstrap", f"backdrop-{index}-{attempt}")["ticket"]
                      for attempt in range(2)]
            for index, project in enumerate(projects)
        })
        node_modules = str((web_dir / "node_modules").resolve())
        env["NODE_PATH"] = f"{node_modules}:{env['NODE_PATH']}" if env.get("NODE_PATH") else node_modules
        if args.junit:
            env["FSUSBLOG_WEB_JUNIT"] = str(pathlib.Path(args.junit).resolve())

        cmd = ["pnpm", "run", "test:e2e"]
        for proj in args.project:
            cmd.extend(["--project", proj])
        if args.grep:
            cmd.extend(["--grep", args.grep])
        res = subprocess.run(cmd, cwd=str(web_dir), env=env)
        return res.returncode


if __name__ == "__main__":
    raise SystemExit(main())
