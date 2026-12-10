#!/usr/bin/env python3
"""Exercise and measure the published article pilot against the same disposable database."""
from __future__ import annotations

import argparse
import base64
import gzip
import hashlib
import json
import os
import pathlib
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import uuid
from html import unescape

ROOT = pathlib.Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT))

from tests.e2e.base import E2EStack, isolated_stack
from tests.support.aeds_client import aeds_text, decode_aeds, encode_aeds, make_tiny_png
from tests.support.http_client import cookie_header


SFC_ID_ENV = "FSUSBLOG_PUBLIC_ARTICLE_SFC_ID"
EDITOR_PREWARM_ENV = "FSUSBLOG_PUBLIC_ARTICLE_EDITOR_PREWARM"
SFC_MARKER = b"data-fsus-article-pilot"
ARTICLE_CHROME_META = re.compile(rb'<meta name="fsus-article-chrome" content="([^"<>]*)">')
INDEX_CHROME_META = re.compile(rb'<meta name="fsus-public-chrome" content="([^"<>]*)">')
PREVIOUS_ARTICLE_BODY = "An earlier article for chronological navigation."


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


def seed_previous_article(stack: E2EStack) -> tuple[int, str]:
    title = "Older < & article"
    _, _, auth = stack.ensure_admin()
    payload = struct.pack("<iq", 0, 0) + uuid.uuid4().bytes + aeds_text(title) + aeds_text(PREVIOUS_ARTICLE_BODY)
    status, _, _, response = stack.req("POST", "/api/v2/authoring/save.aeds", encode_aeds(32771, payload), auth)
    frame, draft = decode_aeds(response)
    assert status == 200 and frame == 32770
    article = struct.unpack_from("<i", draft)[0]
    command(stack, "publish", article, title, PREVIOUS_ARTICLE_BODY)
    return article, title


def seed_reader_metadata(stack: E2EStack, article: int) -> dict:
    category, first_tag = '系统 <strong> & "内核"', '标签 <b> & "热路径"'
    stack.sql(f"""
        UPDATE public.category SET name = $label${category}$label$ WHERE id = {stack.cat_id};
        UPDATE public.tag SET name = $label${first_tag}$label$ WHERE id = {stack.tag_ids[0]};
    """)
    gallery = stack.ensure_media_attached()
    _, jar, auth = stack.ensure_admin()
    status, _, _, response = stack.req(
        "POST", "/api/v2/media/upload.aeds?name=pilot-cover.png", make_tiny_png((0xB0, 0x20, 0x30, 0xFF)),
        {**auth, "Content-Type": "image/png", "Cookie": cookie_header(jar),
         "X-Fsus-Client-Mutation-Id": str(uuid.uuid4())},
    )
    assert status == 200
    frame, uploaded = decode_aeds(response)
    assert frame == 32795
    cover = uuid.UUID(bytes=uploaded[9:25])
    revision = int(stack.sql(f"SELECT revision FROM public.article WHERE id = {article}"))
    payload = struct.pack("<iq", article, revision) + uuid.uuid4().bytes + cover.bytes
    status, _, _, response = stack.req("POST", "/api/v2/authoring/draft/cover.aeds", encode_aeds(33061, payload), auth)
    assert status == 200 and decode_aeds(response)[0] == 32770
    command(stack, "publish", article, stack.art_title, stack.art_body)

    publication = int(stack.sql(f"SELECT publication_id FROM public.article_publication WHERE article_id = {article}"))

    def image(asset: uuid.UUID) -> str:
        digest = stack.sql(f"""
            SELECT encode(content_hash, 'hex') FROM public.article_publication_media
            WHERE article_id = {article} AND publication_id = {publication} AND asset_id = '{asset}'
        """)
        assert len(digest) == 96
        return f"/public-media/{article}/{publication}/{digest}"

    return dict(publication=str(publication), links=[(f"/category/{stack.cat_id}", category)] + [
        (f"/tag/{tag}", f"#{label}") for tag, label in zip(stack.tag_ids, (first_tag, "WAND", "PostgreSQL18"))
    ], cover=image(cover), gallery=image(gallery), listing=f"/api/v2/public/articles/{article}/{publication}/media.aeds")


def article_slot(html: bytes, marker: bytes) -> str:
    pattern = (
        rb"<span\b[^>]*\s" + re.escape(marker)
        + rb"(?=[\s=>])[^>]*>(?:<!--\[-->)?([^<]*)(?:<!--\]-->)?</span>"
    )
    matches = re.findall(pattern, html)
    assert len(matches) == 1, marker
    return unescape(matches[0].decode())


def seed_reader_chrome(stack: E2EStack, article: int) -> dict:
    route = f"/article/{article}"
    _, _, auth = stack.ensure_admin()
    coordinate = b"data-fsus-article-coordinate"
    neighbors = b"data-fsus-article-neighbors-bootstrap"
    status, _, _, baseline = stack.req("GET", route)
    assert status == 200 and SFC_MARKER in baseline
    original_coordinate = article_slot(baseline, coordinate)
    original_neighbors = article_slot(baseline, neighbors)

    def verify_payload(html: bytes, expected: list) -> None:
        head = html.split(b"</head>", 1)[0]
        matches = ARTICLE_CHROME_META.findall(head)
        assert len(matches) == 1
        assert json.loads(unescape(matches[0].decode())) == expected

    def verify_index_payload(brand: list[str], seo: dict, legal: dict | None) -> None:
        for path, locale in (("/", "zh-CN"), ("/archive", "en")):
            status, _, _, html = stack.req("GET", path, headers={"Cookie": f"fsus_locale={locale}"})
            head = html.split(b"</head>", 1)[0]
            assert status == 200 and f'<html lang="{locale}">'.encode() in head
            matches = INDEX_CHROME_META.findall(head)
            assert len(matches) == 1
            assert json.loads(unescape(matches[0].decode())) == [
                [*brand, seo["title"], seo["author"]], legal,
            ]

    verify_payload(baseline, [["", "", ""], None])

    def refresh(seo: dict, compliance: dict) -> bytes:
        # Change only the disposable site configuration, then use the normal authenticated snapshot refresh.
        seo_json = json.dumps(seo, ensure_ascii=False)
        compliance_json = json.dumps(compliance, ensure_ascii=False)
        stack.sql(f"""
            UPDATE public.site_config_override
            SET revision = revision + 1, seo_json = $fixture${seo_json}$fixture$,
                compliance_json = $fixture${compliance_json}$fixture$
            WHERE singleton
        """)
        status, _, _, raw = stack.req("POST", "/api/binary/author/cache/actions",
                                      encode_aeds(240, b'{"action":"refresh"}'), auth)
        assert status == 200 and json.loads(decode_aeds(raw)[1])["ok"], (status, raw)
        status, _, _, html = stack.req("GET", route)
        assert status == 200 and SFC_MARKER in html
        assert article_slot(html, coordinate) == original_coordinate
        assert article_slot(html, neighbors) == original_neighbors
        return html

    initial_brand = ["/assets/favicon/favicon-32x32.png", "/assets/favicon/favicon-dark-32x32.png",
                     "/assets/favicon/favicon.svg"]
    restored_brand = ["/assets/favicon/favicon-48x48.png", "/assets/favicon/favicon-dark-48x48.png",
                      "/assets/favicon/favicon-64x64.png"]
    brand_fields = ("siteLogoUrl", "siteLogoDarkUrl", "siteWordmarkUrl")
    title = 'Pilot < & "site" 站点'
    initial_seo = dict(zip(brand_fields, initial_brand), title=title, author='Initial < & "author" 署名')
    restored_seo = dict(zip(brand_fields, restored_brand), title=title, author='Restored < & "author" 新署名')
    initial_legal = {
        "regionMode": "mainland-cn",
        "copyrightStartYear": 2019,
        "copyrightOwner": 'Pilot < & "owner" 版权',
        "copyrightText": 'Pilot < & "rights" 保留',
        "contentLicenseName": "Pilot license",
        "contentLicenseUrl": "https://example.test/pilot-license",
        "icpRecordNumber": "Pilot ICP",
        "icpRecordUrl": "https://example.test/pilot-icp",
        "policeRecordNumber": "Pilot public record",
        "policeRecordUrl": "https://example.test/pilot-record",
        "operatorName": "Pilot operator",
        "contactEmail": "pilot@example.test",
    }
    restored_legal = {
        **initial_legal,
        "copyrightStartYear": 2021,
        "copyrightOwner": "",
        "copyrightText": 'Restored < & "rights" 新声明',
        "contentLicenseName": "Restored license",
        "contentLicenseUrl": "https://example.test/restored-license",
        "operatorName": "Restored operator",
        "contactEmail": "restored@example.test",
    }

    badge = "/assets/favicon/favicon.svg"

    def enabled(legal: dict) -> dict:
        return dict(legal, enabled=True, policeBadgeIconUrl=badge)

    def index_legal(legal: dict) -> dict:
        return dict(legal, policeBadgeIconUrl=badge)

    # Each change leaves the article and its neighbors unchanged. A stale artifact cannot pass.
    verify_payload(refresh(initial_seo, {}), [initial_brand, None])
    verify_index_payload(initial_brand, initial_seo, None)
    verify_payload(refresh(initial_seo, enabled(initial_legal)), [initial_brand, initial_legal])
    verify_index_payload(initial_brand, initial_seo, index_legal(initial_legal))
    no_year = dict(initial_legal, copyrightStartYear=0)
    verify_payload(refresh(initial_seo, enabled(no_year)), [initial_brand, dict(no_year, copyrightStartYear=None)])
    oversize = dict(initial_legal, copyrightText="<" * 1200)
    without_chrome = refresh(initial_seo, enabled(oversize))
    assert b'name="fsus-article-chrome"' not in without_chrome
    status, _, _, index = stack.req("GET", "/")
    assert status == 200 and b'name="fsus-public-chrome"' not in index

    restored = refresh(restored_seo, enabled(restored_legal))
    verify_payload(restored, [restored_brand, restored_legal])
    verify_index_payload(restored_brand, restored_seo, index_legal(restored_legal))
    assert b'<meta name="author" content="Restored &lt; &amp; &quot;author&quot; ' in restored

    def response_frame(path: str, frame: int) -> str:
        status, _, _, body = stack.req("GET", path)
        assert status == 200 and decode_aeds(body)[0] == frame
        return base64.b64encode(body).decode("ascii")

    restoration = {
        "restoreSeo": response_frame("/api/binary/system/seo", 13),
        "restoreCompliance": response_frame("/api/binary/system/compliance", 26),
    }
    verify_payload(refresh(initial_seo, enabled(initial_legal)), [initial_brand, initial_legal])
    verify_index_payload(initial_brand, initial_seo, index_legal(initial_legal))

    for path in ("/login", "/register", "/recover", "/user/comments", "/admin/site", "/about"):
        status, _, _, document = stack.req("GET", path)
        assert status == 200 and INDEX_CHROME_META.search(document) is None, (path, status)

    def browser_brand(brand: list[str], seo: dict, legal: dict) -> dict:
        return dict(
            light=brand[0], dark=brand[1], wordmark=brand[2],
            title=seo["title"], badge=badge,
            owner=legal["copyrightOwner"] or seo["author"], rights=legal["copyrightText"], year=legal["copyrightStartYear"],
            links=[
                [legal["contentLicenseName"], legal["contentLicenseUrl"]],
                [legal["icpRecordNumber"], legal["icpRecordUrl"]],
                [legal["policeRecordNumber"], legal["policeRecordUrl"]],
                [legal["operatorName"], None],
                [legal["contactEmail"], f'mailto:{legal["contactEmail"]}'],
            ],
        )

    return dict(initial=browser_brand(initial_brand, initial_seo, initial_legal),
                restored=browser_brand(restored_brand, restored_seo, restored_legal), **restoration)


def verify_neighbor_snapshot(stack: E2EStack, route: str, html: bytes, previous: tuple[int, str], other: int) -> None:
    coordinate = b"data-fsus-article-coordinate"
    bootstrap = b"data-fsus-article-neighbors-bootstrap"
    original_coordinate = article_slot(html, coordinate)
    older_id, older_title = previous
    newer = [other, stack.art2_title]

    def check_again(expected_older: list | None) -> None:
        status, _, _, fresh = stack.req("GET", route)
        assert status == 200 and SFC_MARKER in fresh
        assert article_slot(fresh, coordinate) == original_coordinate
        assert json.loads(article_slot(fresh, bootstrap)) == [expected_older, newer]

    assert json.loads(article_slot(html, bootstrap)) == [list(previous), newer]
    renamed = 'Retitled <older> & "quoted" 旧文'
    command(stack, "save", older_id, renamed, PREVIOUS_ARTICLE_BODY)
    check_again([older_id, older_title])
    command(stack, "publish", older_id, renamed, PREVIOUS_ARTICLE_BODY)
    check_again([older_id, renamed])
    command(stack, "retract", older_id, renamed, PREVIOUS_ARTICLE_BODY)
    check_again(None)


def verify_sfc_asset(stack: E2EStack, path: str, source: bytes, content_type: str) -> None:
    gzip_headers = {"Accept-Encoding": "gzip"}
    status, headers, _, encoded = stack.req("GET", path, headers=gzip_headers)
    assert status == 200 and headers.get("content-encoding") == "gzip"
    assert headers.get("content-type") == content_type
    assert headers.get("cache-control") == "public, max-age=31536000, immutable"
    assert headers.get("vary") == "Accept-Encoding"
    assert len(encoded) < len(source) and gzip.decompress(encoded) == source

    for accept in ("identity", "gzip;q=0", "gzip;Q=0", "gzip;q=0.", "gzip;q=0.000"):
        status, identity, _, body = stack.req("GET", path, headers={"Accept-Encoding": accept})
        assert status == 200 and body == source and "content-encoding" not in identity
        assert identity.get("vary") == headers["vary"] and identity.get("cache-control") == headers["cache-control"]
    status, weighted, _, body = stack.req("GET", path, headers={"Accept-Encoding": "gzip;q=0.001"})
    assert status == 200 and weighted.get("content-encoding") == "gzip" and body == encoded

    for accept, encoding, length in (("gzip", "gzip", len(encoded)), ("identity", None, len(source))):
        status, head, _, body = stack.req("HEAD", path, headers={"Accept-Encoding": accept})
        assert status == 200 and not body and head.get("content-encoding") == encoding
        assert head.get("content-length") == str(length)
        assert head.get("content-type") == content_type and head.get("vary") == headers["vary"]
        assert head.get("cache-control") == headers["cache-control"]
    assert headers.get("content-length") == str(len(encoded))
    assert stack.req("POST", path)[0] == 404
    print(f"Verified {content_type} gzip and identity bytes, HEAD and immutable caching "
          f"({len(source)} → {len(encoded)} bytes)", flush=True)


def verify_static_sfc_asset(
    stack: E2EStack, dist: pathlib.Path, path: str, content_type: str, *, expected: bytes | None = None,
) -> None:
    source = (dist / path).read_bytes() if expected is None else expected
    for method in ("GET", "HEAD"):
        status, headers, _, body = stack.req(method, f"/{path}", headers={"Accept-Encoding": "gzip"})
        assert status == 200 and body == (source if method == "GET" else b"")
        assert "content-encoding" not in headers and "vary" not in headers
        assert headers.get("content-type") == content_type
        assert headers.get("content-length") == str(len(source))
        assert headers.get("cache-control") == "public, max-age=31536000, immutable"


def verify_style_budget(
    stack: E2EStack, dist: pathlib.Path, manifest_path: pathlib.Path, manifest: dict, route: str, critical: str,
) -> None:
    budget = 256 * 1024
    critical_size = (dist / critical).stat().st_size
    aggregate = "assets/sfc/css-budget-aggregate.css"
    oversized = "assets/sfc/css-budget-oversized.css"
    pattern = b":root { --fsus-budget-fixture: 1; }\n"
    for path, size in ((aggregate, budget - critical_size + 1024), (oversized, budget + 1024)):
        data = (pattern * (size // len(pattern) + 1))[:size]
        (dist / path).write_bytes(data)
        manifest["styles"].append(path)
        manifest["files"][path] = hashlib.sha256(data).hexdigest()
    deferred_style = manifest["deferred"]["styles"][0]
    manifest["styles"].append(deferred_style)
    identity = {key: value for key, value in manifest.items() if key != "version"}
    manifest["version"] = hashlib.sha256(json.dumps(identity, separators=(",", ":")).encode()).hexdigest()
    manifest_path.write_text(json.dumps(manifest))
    stack.restart_server(extra_env={"FSUSBLOG_WEB_DIST_DIR": str(dist)}, pop_env=(SFC_ID_ENV,))
    status, _, _, html = stack.req("GET", route)
    assert status == 200 and SFC_MARKER in html
    for path in (aggregate, oversized, deferred_style):
        assert f'href="/{path}"'.encode() in html
        verify_static_sfc_asset(stack, dist, path, "text/css; charset=utf-8")
    status, headers, _, _ = stack.req("GET", f"/{critical}", headers={"Accept-Encoding": "gzip"})
    assert status == 200 and headers.get("content-encoding") == "gzip"


def verify_snapshot(stack: E2EStack, article: int, other: int, previous: tuple[int, str], dist: pathlib.Path) -> None:
    route = f"/article/{article}"
    _, jar, _ = stack.ensure_admin()
    stack.restart_server(pop_env=(SFC_ID_ENV, EDITOR_PREWARM_ENV))
    before = stack.req("GET", route)
    assert before[0] == 200 and SFC_MARKER in before[3]
    manifest = json.loads((dist / "sfc/public-article/manifest.json").read_text())
    enhancement = manifest["enhancement"]
    critical_style = max(manifest["styles"], key=lambda path: (dist / path).stat().st_size)
    css_type = "text/css; charset=utf-8"
    script_type = "text/javascript; charset=utf-8"
    verify_sfc_asset(stack, f"/{enhancement}", (dist / enhancement).read_bytes(), script_type)
    verify_sfc_asset(stack, f"/{critical_style}", (dist / critical_style).read_bytes(), css_type)
    for path in manifest["deferred"]["styles"]:
        verify_static_sfc_asset(stack, dist, path, css_type)
    font = next(path for path in manifest["files"] if path.endswith(".woff2"))
    verify_static_sfc_asset(stack, dist, font, "font/woff2")
    assert b"Pilot &lt; &amp; article" in before[3]
    assert stack.req("GET", route, headers={"Cookie": cookie_header(jar)})[3] == before[3]
    assert SFC_MARKER in stack.req("GET", f"/article/{other}")[3]
    verify_neighbor_snapshot(stack, route, before[3], previous, other)
    command(stack, "save", article, "Private fixture draft", "Private fixture body")
    assert b"Private fixture" not in stack.req("GET", route)[3]
    command(stack, "publish", article, "Refreshed pilot", "Edited public fixture body.")
    changed = stack.req("GET", route)[3]
    assert SFC_MARKER in changed and b"Edited public fixture body." in changed and b"Private fixture" not in changed

    # Calibrate against the installed SFC shell. Each added ampersand contributes five HTML bytes.
    html_limit = 256 * 1024
    budget_prefix = "Budget fallback.\n\n"
    calibration_ampersands = 1024
    command(stack, "publish", article, "Fallback article", budget_prefix + "&" * calibration_ampersands)
    status, _, _, calibrated = stack.req("GET", route)
    chrome_meta = ARTICLE_CHROME_META.search(calibrated)
    assert status == 200 and SFC_MARKER in calibrated and chrome_meta is not None
    chrome_size = len(chrome_meta[0])
    bare_size = len(calibrated) - chrome_size
    # Leave room for a new publication coordinate while keeping the optional meta outside the page budget.
    ampersands = calibration_ampersands + (html_limit - bare_size - 64) // len("&amp;")
    command(stack, "publish", article, "Fallback article", budget_prefix + "&" * ampersands)
    status, _, _, near_limit = stack.req("GET", route)
    assert status == 200 and SFC_MARKER in near_limit and b'name="fsus-article-chrome"' not in near_limit
    assert len(near_limit) <= html_limit < len(near_limit) + chrome_size

    for body in (
        "Budget fallback.\n\n" + "word " * 14_000,
        "Budget fallback.\n\n" + "&" * 52_000,
        "Budget fallback.\n\n```text\nRich Markdown\n```",
    ):
        command(stack, "publish", article, "Fallback article", body)
        status, _, _, fallback = stack.req("GET", route)
        assert status == 200 and SFC_MARKER not in fallback and b"Budget fallback." in fallback
    command(stack, "publish", article, "Refreshed pilot", "Edited public fixture body.")
    assert SFC_MARKER in stack.req("GET", route)[3]

    with tempfile.TemporaryDirectory(prefix="fsusblog_pilot_dist_") as directory:
        broken = pathlib.Path(directory)
        shutil.copytree(dist, broken, dirs_exist_ok=True)
        manifest_path = broken / "sfc" / "public-article" / "manifest.json"
        manifest = json.loads(manifest_path.read_text())
        (broken / manifest["deferred"]["script"]).unlink()
        for failure in ("missing asset", "wrong version"):
            if failure == "wrong version":
                shutil.copyfile(dist / manifest["deferred"]["script"], broken / manifest["deferred"]["script"])
                manifest_path.write_text(json.dumps({**manifest, "version": "0" * 64}))
            stack.restart_server(extra_env={"FSUSBLOG_WEB_DIST_DIR": str(broken)}, pop_env=(SFC_ID_ENV,))
            status, _, _, fallback = stack.req("GET", route)
            assert status == 200 and SFC_MARKER not in fallback and b"Edited public fixture body." in fallback, failure
            verify_static_sfc_asset(stack, broken, critical_style, css_type)
        verify_style_budget(stack, broken, manifest_path, manifest, route, critical_style)
        # The admitted font still has its verified bytes after the disposable file is removed.
        source = (broken / font).read_bytes()
        (broken / font).unlink()
        verify_static_sfc_asset(stack, broken, font, "font/woff2", expected=source)

    stack.restart_server(extra_env={SFC_ID_ENV: "0"})
    assert SFC_MARKER not in stack.req("GET", route)[3]
    verify_static_sfc_asset(stack, dist, enhancement, script_type)
    verify_static_sfc_asset(stack, dist, critical_style, css_type)
    verify_static_sfc_asset(stack, dist, font, "font/woff2")
    stack.restart_server(pop_env=(SFC_ID_ENV,))
    assert SFC_MARKER in stack.req("GET", route)[3]
    command(stack, "retract", article, "Refreshed pilot", "Edited public fixture body.")
    assert stack.req("GET", route)[0] == 404
    print("Snapshot checks passed for neighbor refresh, default admission, draft isolation, edit, budgets, asset mismatch, rollback and retraction.", flush=True)


def verify_snapshot_window(stack: E2EStack, article: int) -> None:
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
    newest, last_in, first_out = map(int, stack.sql("""
        SELECT id FROM (
            SELECT id, row_number() OVER (ORDER BY created_at DESC, id DESC) AS slot
            FROM public.article WHERE title = 'Pilot prewarm filler'
        ) ranked WHERE slot IN (1, 32, 33) ORDER BY slot
    """).split())
    stack.restart_server(pop_env=(SFC_ID_ENV,))
    assert SFC_MARKER in stack.req("GET", f"/article/{last_in}")[3]
    assert SFC_MARKER not in stack.req("GET", f"/article/{first_out}")[3]
    status, _, _, legacy = stack.req("GET", f"/article/{article}")
    assert status == 200 and SFC_MARKER not in legacy
    command(stack, "retract", newest, "Pilot prewarm filler", "Fixture body.")
    assert SFC_MARKER in stack.req("GET", f"/article/{first_out}")[3]

    stack.restart_server(extra_env={SFC_ID_ENV: str(article)})
    status, _, _, selected = stack.req("GET", f"/article/{article}")
    assert status == 200 and SFC_MARKER in selected
    assert SFC_MARKER not in stack.req("GET", f"/article/{last_in}")[3]
    print("Default selection stopped at slot 32, followed publication changes, and allowed an explicit cold article.", flush=True)


def authority_failures(stack: E2EStack) -> dict[int, str]:
    status, _, _, missing = stack.req("GET", "/api/v2/identity/refresh/article-pilot-missing-route.aeds")
    assert status == 404 and decode_aeds(missing)[0] == 251
    forbidden = bytearray(584)
    struct.pack_into("<BB2xi", forbidden, 0, 5, 3, 403)
    message = b"WAF_BLOCKED"
    forbidden[8:8 + len(message)] = message
    return {404: base64.b64encode(missing).decode(), 403: base64.b64encode(encode_aeds(251, forbidden)).decode()}


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--candidate-dist", type=pathlib.Path, default=ROOT / "web/dist")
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
        previous = None if args.runs else seed_previous_article(stack)
        stack.art_title = "Pilot < & article"
        stack.art_body = "## Public reading\n\nAn article with an [archive link](/archive) and published comments.\n\n" + stack.art_body
        article, other = stack.ensure_articles()
        seed_comments(stack, article)
        _, jar, _ = stack.ensure_admin()
        candidate_server = stack.server_bin
        metadata = None if args.runs else seed_reader_metadata(stack, article)
        chrome = None if args.runs else seed_reader_chrome(stack, article)
        failures = None if args.runs else authority_failures(stack)

        def run(variant: str, trial: int, *, speculation: bool = False, prewarm_off: bool = False) -> None:
            pilot = variant == "pilot"
            baseline = variant == "baseline"
            dist = args.baseline_dist.resolve(strict=True) if baseline else candidate
            revision = args.baseline_revision if baseline else args.candidate_revision
            stack.server_bin = args.baseline_server.resolve(strict=True) if baseline else candidate_server
            config = {"FSUSBLOG_WEB_DIST_DIR": str(dist)}
            if not pilot:
                config[SFC_ID_ENV] = "0"
            if prewarm_off:
                config[EDITOR_PREWARM_ENV] = "0"
            stack.restart_server(extra_env=config, pop_env=(SFC_ID_ENV, EDITOR_PREWARM_ENV))
            job = dict(variant=variant, trial=trial, measure=bool(args.runs), revision=revision,
                       origin=stack.origin, article=article, title=stack.art_title, cookies=list(jar.items()),
                       dist=str(dist), output=str(args.output.resolve()), prewarmOff=prewarm_off,
                       metadata=metadata, chrome=chrome, authorityFailures=failures,
                       neighbors=dict(previous=previous, next=(other, stack.art2_title)),
                       readOnlyArticle=other if speculation else None)
            subprocess.run(["node", str(pathlib.Path(__file__).with_name("article_pilot.mjs"))],
                           env={**os.environ, "FSUS_ARTICLE_PILOT_JOB": json.dumps(job)}, check=True)

        if args.runs:
            for trial in range(args.runs):
                for variant in (("baseline", "pilot") if trial % 2 == 0 else ("pilot", "baseline")):
                    run(variant, trial)
        else:
            seed_comments(stack, other)
            stack.sql(f"INSERT INTO public.v1_article_comment_policy (article_id, comment_mode) VALUES ({other}, 'readonly')")
            run("pilot", 0, speculation=True)
            run("pilot", 0, prewarm_off=True)
            run("fallback", 0)
            assert previous is not None
            verify_snapshot(stack, article, other, previous, candidate)
            verify_snapshot_window(stack, other)


if __name__ == "__main__":
    main()
