#!/usr/bin/env python3
"""Run alternating cold-navigation comparisons against one disposable publication database."""
from __future__ import annotations

import argparse
import hashlib
import json
import pathlib
import random
import struct
import subprocess
import sys
import uuid
import zlib

ROOT = pathlib.Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT))

from tests.e2e.base import isolated_stack
from tests.support.aeds_client import decode_aeds, encode_aeds
from tests.support.http_client import cookie_header
from run_article_pilot import command, seed_comments


def cover_png(seed: int) -> bytes:
    # An opaque, landscape photo-sized fixture exercises decoding and first-paint layout.
    def chunk(kind: bytes, data: bytes) -> bytes:
        return struct.pack(">I", len(data)) + kind + data + struct.pack(">I", zlib.crc32(kind + data))

    width, height = 960, 480
    noise = random.Random(seed)
    pixels = bytearray()
    for y in range(height):
        pixels.append(0)
        for x in range(width):
            jitter = noise.randrange(16)
            pixels.extend((32 + x // 8 + jitter, 49 + y // 4 + jitter, 117 + x // 16 + jitter))
    return (b"\x89PNG\r\n\x1a\n"
            + chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0))
            + chunk(b"IDAT", zlib.compress(pixels))
            + chunk(b"IEND", b""))


def save_cover(stack, article: int, seed: int) -> str:
    _, jar, auth = stack.ensure_admin()
    png = cover_png(seed)
    status, _, _, raw = stack.req("POST", "/api/v2/media/upload.aeds?name=cover.png", png, {
        "Content-Type": "image/png",
        "Origin": stack.origin,
        "Sec-Fetch-Site": "same-origin",
        "Cookie": cookie_header(jar),
        "X-Fsus-Client-Mutation-Id": str(uuid.uuid4()),
    })
    assert status == 200, ("upload", status)
    frame, data = decode_aeds(raw)
    assert frame == 32795
    revision = int(stack.sql(f"SELECT revision FROM public.article WHERE id = {article}"))
    payload = struct.pack("<iq", article, revision) + uuid.uuid4().bytes + data[9:25]
    status, _, _, _ = stack.req("POST", "/api/v2/authoring/draft/cover.aeds", encode_aeds(33061, payload), auth)
    assert status == 200, ("draft cover", status)
    asset = uuid.UUID(bytes=data[9:25])
    return stack.sql(f"SELECT encode(content_hash, 'hex') FROM public.private_media WHERE id = '{asset}'")


def published_cover(stack, article: int, check_digest: bool) -> str:
    coordinate = stack.sql(f"""
        SELECT cover.publication_id || '/' || encode(cover.content_hash, 'hex')
        FROM public.article_publication_cover cover
        JOIN public.article_publication live USING (article_id, publication_id)
        WHERE cover.article_id = {article}
    """)
    assert coordinate, "The authoring flow did not publish the cover"
    url = f"/public-media/{article}/{coordinate}"
    status, headers, _, published = stack.req("GET", url)
    assert status == 200 and headers.get("content-type") == "image/png" and published.startswith(b"\x89PNG"), (
        "cover", status, headers.get("content-type"), len(published), published[:12],
    )
    if check_digest:
        assert hashlib.sha384(published).hexdigest() == coordinate.split("/")[1]
    return url


def verify_cover(stack, article: int, original: str, title: str, body: str) -> None:
    route = f"/article/{article}"
    marker = b'data-fsus-article-pilot'
    _, jar, _ = stack.ensure_admin()
    anonymous = stack.req("GET", route)[3]
    assert marker in anonymous and anonymous.count(original.encode()) == 1
    assert stack.req("GET", route, headers={"Cookie": cookie_header(jar)})[3] == anonymous

    draft_digest = save_cover(stack, article, 55)
    draft = stack.req("GET", route)[3]
    assert original.encode() in draft and draft_digest.encode() not in draft
    command(stack, "publish", article, title, body)
    replacement = published_cover(stack, article, check_digest=True)
    assert replacement != original and replacement.endswith(draft_digest)
    revised = stack.req("GET", route)[3]
    assert revised.count(replacement.encode()) == 1 and original.encode() not in revised
    assert stack.req("GET", original)[0] == 404

    command(stack, "retract", article, title, body)
    assert stack.req("GET", route)[0] == 404 and stack.req("GET", replacement)[0] == 404
    print("Managed cover check passed for draft isolation, matching bytes, republish and retraction.", flush=True)


def build(spec: str) -> dict[str, str]:
    label, sha, root = spec.split("=", 2)
    checkout = pathlib.Path(root).resolve(strict=True)
    return dict(label=label, revision=sha, server=str(checkout / "build/bin/fsusblog-server"),
                dist=str((checkout / "web/dist") if (checkout / "web/dist").exists() else (checkout / "web/src/Web/dist")))


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--baseline", required=True, type=build, help="label=commit=checkout")
    parser.add_argument("--pilot", required=True, type=build, help="label=commit=checkout")
    parser.add_argument("--optimized", type=build, help="label=commit=checkout")
    parser.add_argument("--rounds", type=int, default=3)
    parser.add_argument("--calibration-rounds", type=int, default=2)
    parser.add_argument("--throttled", action="store_true")
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--read-only", action="store_true", help="Measure navigation without opening the editor")
    mode.add_argument("--editor-only", action="store_true", help="Measure the editor on the cover-free article")
    parser.add_argument("--optimized-only", action="store_true", help="Compare the pilot and optimized builds after legacy calibration")
    parser.add_argument("--idle-profile", action="store_true", help="Measure editor readiness, idle warming and click feedback")
    parser.add_argument("--guest-editor-cold", action="store_true",
                        help="Compare an already-prewarming pilot with a candidate that skips guest prewarming.")
    parser.add_argument("--proof", action="store_true", help="Also verify the counted dwell receipt through Chromium")
    parser.add_argument("--output", type=pathlib.Path, required=True)
    args = parser.parse_args()
    if args.rounds < 1 or args.calibration_rounds < 1:
        parser.error("Round counts must be positive.")
    if args.optimized_only and not args.optimized:
        parser.error("--optimized-only requires an optimized build.")
    if args.idle_profile and not args.optimized_only:
        parser.error("--idle-profile measures two pilot builds and requires --optimized-only.")
    if args.guest_editor_cold and not args.idle_profile:
        parser.error("--guest-editor-cold requires --idle-profile.")
    if not args.output.is_absolute():
        args.output = args.output.resolve()
    args.output.mkdir(parents=True, exist_ok=True)
    runner = pathlib.Path(__file__).with_name("article_pilot_idle.mjs") if args.idle_profile else pathlib.Path(__file__).with_suffix(".mjs")

    with isolated_stack(prefix="fsusblog_perf_", extra_env={"FSUSBLOG_WEB_DIST_DIR": args.pilot["dist"]}) as stack:
        title = "Pilot < & article"
        body = "## Public reading\n\nAn article with an [archive link](/archive) and published comments.\n\n" + stack.art_body
        stack.art_title = stack.art2_title = title
        stack.art_body = stack.art2_body = body
        plain, covered = stack.ensure_articles()
        save_cover(stack, covered, 54)
        command(stack, "publish", covered, title, body)
        cover = published_cover(stack, covered, check_digest=bool(args.optimized))
        seed_comments(stack, plain)
        seed_comments(stack, covered)
        _, jar, _ = stack.ensure_admin()

        def run(variant: dict[str, str], pair: str, trial: int, limb: int, article: int, image: str) -> None:
            stack.server_bin = pathlib.Path(variant["server"])
            is_pilot = variant is not args.baseline
            stack.restart_server(extra_env={
                "FSUSBLOG_WEB_DIST_DIR": variant["dist"],
                "FSUSBLOG_PUBLIC_ARTICLE_SFC_ID": str(article if is_pilot else 0),
            })
            job = dict(**variant, pilot=is_pilot, optimized=variant is args.optimized, pair=pair, trial=trial, limb=limb,
                       origin=stack.origin, article=article, title=title, cover=image, cookies=list(jar.items()),
                       guestEditorComparison=args.guest_editor_cold,
                       throttled=args.throttled, readOnly=args.read_only, editorOnly=args.editor_only, proof=args.proof and pair != "calibration" and trial == 0 and not image,
                       output=str(args.output))
            total_query = f"SELECT COALESCE((SELECT views FROM public.article_read_total WHERE article_id = {article}), 0)"
            before = int(stack.sql(total_query)) if job["proof"] else 0
            subprocess.run(["node", str(runner)], input=json.dumps(job), text=True, check=True)
            if job["proof"]:
                assert int(stack.sql(total_query)) > before, "Browser dwell proof did not increase the verified count"
                print(f"{variant['label']}: visible dwell increased the verified-read count", flush=True)

        for article, image in ((plain, ""), (covered, cover)):
            if args.editor_only and image:
                continue
            pairs = [] if args.editor_only else [("calibration", args.calibration_rounds, (args.pilot, args.pilot))]
            if not args.optimized_only:
                pairs.append(("original", args.rounds, (args.baseline, args.pilot)))
            if args.optimized:
                pairs.append(("optimized", args.rounds, (args.pilot, args.optimized)))
            for name, rounds, variants in pairs:
                for trial in range(rounds):
                    order = variants if trial % 2 == 0 else variants[::-1]
                    for limb, variant in enumerate(order):
                        run(variant, name, trial, limb, article, image)
        if args.optimized and not args.editor_only:
            stack.server_bin = pathlib.Path(args.optimized["server"])
            stack.restart_server(extra_env={
                "FSUSBLOG_WEB_DIST_DIR": args.optimized["dist"],
                "FSUSBLOG_PUBLIC_ARTICLE_SFC_ID": str(covered),
            })
            verify_cover(stack, covered, cover, title, body)


if __name__ == "__main__":
    main()
