#!/usr/bin/env python3
"""Exercise and measure the published article pilot against the same disposable database."""
from __future__ import annotations

import argparse
import json
import os
import pathlib
import shutil
import struct
import subprocess
import sys
import tempfile
import uuid

ROOT = pathlib.Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT))

from tests.e2e.base import E2EStack, isolated_stack
from tests.support.aeds_client import aeds_text, encode_aeds
from tests.support.http_client import cookie_header


def seed_comments(stack: E2EStack, article: int) -> None:
    # Use the same bounded public-tree fixture shape as the comment visibility suite.
    stack.sql(f"""
        INSERT INTO public.comment
          (article_id, id, root_id, depth, moderation_status, deleted,
           body, author_mode, display_name, display_language, created_at)
        SELECT {article}, i, i, 0, 1, false, 'Pilot comment ' || i, 3, 'Fixture', 'en', clock_timestamp()
        FROM generate_series(300, 321) i;
        INSERT INTO public.comment
          (article_id, id, parent_id, root_id, parent_depth, reply_to_id, depth, moderation_status, deleted,
           body, author_mode, display_name, display_language, created_at)
        VALUES ({article}, 400, 321, 321, 0, 321, 1, 1, false, 'Pilot permalink reply', 3, 'Fixture', 'en', clock_timestamp());
    """)
    stack.admin_sql("SELECT setval(pg_get_serial_sequence('public.comment', 'id'), 400, true)")


def command(stack: E2EStack, action: str, article: int, title: str, body: str) -> None:
    _, _, auth = stack.ensure_admin()
    revision = int(stack.sql(f"SELECT revision FROM public.article WHERE id = {article}"))
    payload = struct.pack("<iq", article, revision) + uuid.uuid4().bytes + aeds_text(title) + aeds_text(body)
    status, _, _, response = stack.req("POST", f"/api/v2/authoring/{action}.aeds", encode_aeds(32771, payload), auth)
    assert status == 200, (action, status, response)


def verify_snapshot(stack: E2EStack, article: int, other: int, dist: pathlib.Path) -> None:
    route = f"/article/{article}"
    marker = b'data-fsus-article-pilot'
    _, jar, _ = stack.ensure_admin()
    before = stack.req("GET", route)
    assert before[0] == 200 and marker in before[3]
    assert b"Pilot &lt; &amp; article" in before[3]
    assert stack.req("GET", route, headers={"Cookie": cookie_header(jar)})[3] == before[3]
    assert marker not in stack.req("GET", f"/article/{other}")[3]
    command(stack, "save", article, "Private fixture draft", "Private fixture body")
    assert b"Private fixture" not in stack.req("GET", route)[3]
    command(stack, "publish", article, "Refreshed pilot", "Edited public fixture body.")
    changed = stack.req("GET", route)[3]
    assert marker in changed and b"Edited public fixture body." in changed and b"Private fixture" not in changed

    with tempfile.TemporaryDirectory(prefix="fsusblog_pilot_dist_") as directory:
        broken = pathlib.Path(directory)
        shutil.copytree(dist, broken, dirs_exist_ok=True)
        manifest = json.loads((broken / "sfc" / "public-article" / "manifest.json").read_text())
        (broken / manifest["deferred"]["script"]).unlink()
        stack.restart_server(extra_env={"FSUSBLOG_WEB_DIST_DIR": str(broken), "FSUSBLOG_PUBLIC_ARTICLE_SFC_ID": str(article)})
        assert marker not in stack.req("GET", route)[3]

    stack.restart_server(extra_env={"FSUSBLOG_WEB_DIST_DIR": str(dist), "FSUSBLOG_PUBLIC_ARTICLE_SFC_ID": "0"})
    assert marker not in stack.req("GET", route)[3]
    stack.restart_server(extra_env={"FSUSBLOG_WEB_DIST_DIR": str(dist), "FSUSBLOG_PUBLIC_ARTICLE_SFC_ID": str(article)})
    assert marker in stack.req("GET", route)[3]
    command(stack, "retract", article, "Refreshed pilot", "Edited public fixture body.")
    assert stack.req("GET", route)[0] == 404
    print("Snapshot checks passed for draft isolation, edit, asset mismatch, rollback and retraction.", flush=True)


def verify_older_article(stack: E2EStack, article: int, dist: pathlib.Path) -> None:
    stack.sql(f"""
        BEGIN;
        WITH filler AS (
            INSERT INTO public.article
                (owner_id, revision, title, body, published_revision, publication_count, deleted)
            SELECT source.owner_id, 1, 'Pilot prewarm filler', 'Fixture body.', 1, 1, false
            FROM public.article source CROSS JOIN generate_series(1, 1200)
            WHERE source.id = {article}
            RETURNING id, revision, title, body, created_at
        )
        INSERT INTO public.article_revision (article_id, revision, title, body, happened_at)
        SELECT id, revision, title, body, created_at FROM filler;
        INSERT INTO public.article_publication (article_id, revision, published_at)
        SELECT id, revision, created_at FROM public.article WHERE title = 'Pilot prewarm filler';
        COMMIT;
    """)
    newer = stack.sql(f"""
        SELECT count(*) FROM public.article candidate
        JOIN public.article_publication publication ON publication.article_id = candidate.id
        JOIN public.article selected ON selected.id = {article}
        WHERE (candidate.created_at, candidate.id) > (selected.created_at, selected.id)
    """)
    assert int(newer) >= 1200
    stack.restart_server(extra_env={"FSUSBLOG_WEB_DIST_DIR": str(dist), "FSUSBLOG_PUBLIC_ARTICLE_SFC_ID": str(article)})
    status, _, _, html = stack.req("GET", f"/article/{article}")
    assert status == 200 and b"data-fsus-article-pilot" in html
    print("The first request served the selected article from beyond the regular snapshot prewarm limit.", flush=True)


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--candidate-dist", type=pathlib.Path, default=ROOT / "web/src/Web/dist")
    parser.add_argument("--baseline-dist", type=pathlib.Path)
    parser.add_argument("--baseline-server", type=pathlib.Path)
    parser.add_argument("--baseline-revision")
    parser.add_argument("--candidate-revision", required=True)
    parser.add_argument("--runs", type=int, default=0, help="Number of paired cold/warm trials per layout. Zero runs checks.")
    parser.add_argument("--output", type=pathlib.Path, default=ROOT / "build/article-pilot-results")
    args = parser.parse_args()
    if args.runs < 0 or (args.runs and not (args.baseline_dist and args.baseline_server and args.baseline_revision)):
        parser.error("Paired measurements require the baseline web distribution, server binary and revision.")
    candidate = args.candidate_dist.resolve(strict=True)

    with isolated_stack(prefix="fsusblog_pilot_", extra_env={"FSUSBLOG_WEB_DIST_DIR": str(candidate)}) as stack:
        stack.art_title = "Pilot < & article"
        stack.art_body = "## Public reading\n\nAn article with an [archive link](/archive) and published comments.\n\n" + stack.art_body
        article, other = stack.ensure_articles()
        seed_comments(stack, article)
        _, jar, _ = stack.ensure_admin()
        candidate_server = stack.server_bin

        def run(variant: str, trial: int) -> None:
            pilot = variant == "pilot"
            dist = candidate if pilot else args.baseline_dist.resolve(strict=True)
            revision = args.candidate_revision if pilot else args.baseline_revision
            stack.server_bin = candidate_server if pilot else args.baseline_server.resolve(strict=True)
            stack.restart_server(extra_env={"FSUSBLOG_WEB_DIST_DIR": str(dist), "FSUSBLOG_PUBLIC_ARTICLE_SFC_ID": str(article if pilot else 0)})
            job = dict(variant=variant, trial=trial, measure=bool(args.runs), revision=revision,
                       origin=stack.origin, article=article, title=stack.art_title, cookies=list(jar.items()),
                       dist=str(dist), output=str(args.output.resolve()))
            subprocess.run(["node", str(pathlib.Path(__file__).with_name("article_pilot.mjs"))],
                           env={**os.environ, "FSUS_ARTICLE_PILOT_JOB": json.dumps(job)}, check=True)

        if args.runs:
            for trial in range(args.runs):
                for variant in (("baseline", "pilot") if trial % 2 == 0 else ("pilot", "baseline")):
                    run(variant, trial)
        else:
            run("pilot", 0)
            verify_snapshot(stack, article, other, candidate)
            verify_older_article(stack, other, candidate)


if __name__ == "__main__":
    main()
