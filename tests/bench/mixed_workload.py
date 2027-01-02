"""Scheduled operations on a fresh, disposable publication database."""
from __future__ import annotations

import contextlib
import http.client
import math
import struct
import time
import uuid

from tests.bench.bench_http_arrivals import Request
from tests.e2e.base import E2EStack
from tests.support.aeds_client import aeds_text, decode_aeds, encode_aeds

CYCLE = 100
PREWARM = 1200
EXPORT = "/api/binary/author/content/export"


def seed(stack: E2EStack, count: int) -> list[int]:
    """Include a distinct older, non-prewarmed publication for each first read."""
    article, _ = stack.ensure_articles()
    stack.ensure_media_attached()
    # Match the snapshot's created_at DESC ordering. Keep the two API publications hot.
    # Only seed the disposable cluster, offline with its server stopped.
    stack.server.stop()
    stack.sql(f"""
        WITH a AS (
            INSERT INTO public.article
                (owner_id, revision, title, body, published_revision, publication_count, deleted, created_at)
            SELECT owner_id, 1, 'Archive ' || n, repeat('Scheduled archive reading. ', 32),
                   1, 1, false, timestamp '2020-01-01' + n * interval '1 second'
            FROM public.article CROSS JOIN generate_series(1, {PREWARM + count}) n WHERE id = {article}
            RETURNING id, title, body, created_at
        ), r AS (
            INSERT INTO public.article_revision (article_id, revision, title, body, happened_at)
            SELECT id, 1, title, body, created_at FROM a RETURNING article_id, happened_at
        )
        INSERT INTO public.article_publication (article_id, revision, publication_no, published_at)
        SELECT article_id, 1, 1, happened_at FROM r;
    """)
    ids = stack.sql(f"""
        SELECT a.id FROM public.article a JOIN public.article_publication p ON a.id = p.article_id
        ORDER BY a.created_at, a.id LIMIT {count}
    """)
    stack.restart_server()
    return [int(value) for value in ids.splitlines()]


def authoring(stack: E2EStack, index: int, timeout: float) -> tuple[int, int]:
    """One scheduled CRUD transaction. Never replay a previously accepted mutation."""
    article = revision = size = 0
    fields = aeds_text(f"Scheduled draft {index}") + aeds_text("Initial text")
    for step in ("create", "read", "update", "publish", "retract", "delete"):
        if step == "read":
            path = f"/api/v2/authoring/draft/{article}.aeds"
            status, _, _, raw = stack.req("GET", path, headers=stack.auth_hdrs, timeout=timeout)
        else:
            if step == "update":
                fields = aeds_text(f"Scheduled draft {index}") + aeds_text("## Revision\n" + "Reading. " * 96)
            command = "save" if step in ("create", "update") else step
            frame = encode_aeds(32771, struct.pack("<iq", article, revision) + uuid.uuid4().bytes + fields)
            status, _, _, raw = stack.req("POST", f"/api/v2/authoring/{command}.aeds",
                                          frame, stack.auth_hdrs, timeout=timeout)
        size += len(raw)
        if status != 200:
            return status, size
        try:
            kind, payload = decode_aeds(raw)
        except AssertionError as exc:
            raise ValueError("Malformed authoring receipt") from exc
        if step == "delete":
            if kind != 240:
                raise ValueError("Expected delete success")
        else:
            if step == "create" and len(payload) >= 12:
                article = struct.unpack_from("<i", payload)[0]
            revision += int(step != "read")
            expected = struct.pack("<iq", article, revision) + fields + bytes([step == "publish"])
            if kind != 32770 or article <= 0 or payload != expected:
                raise ValueError("Unexpected authoring receipt")
    return 200, size


def slow_export(stack: E2EStack, timeout: float) -> tuple[int, int]:
    with contextlib.closing(http.client.HTTPConnection("127.0.0.1", stack.http_port, timeout=timeout)) as conn:
        conn.request("GET", EXPORT, headers=stack.auth_hdrs)
        response = conn.getresponse()
        size = 0
        while chunk := response.read(16384):
            if response.status == 200 and not size and not chunk.startswith(b"PK\x03\x04"):
                raise ValueError("Invalid ZIP header")
            size += len(chunk)
            time.sleep(0.005)
        if response.length or not size and response.status == 200:
            raise ValueError("Incomplete export")
        return response.status, size


def mixed(stack: E2EStack, count: int, timeout: float) -> list[Request]:
    cold = seed(stack, math.ceil(count / CYCLE))
    article = f"/api/binary/article/{stack.art_id}.aeds"
    reads = [Request("hot", article, prefix=b"AEDS"),
             Request("rss", "/feed/rss.xml", prefix=b"<"),
             Request("search", "/api/v2/public/search.aeds?q=WAND", prefix=b"AEDS"),
             Request("media", "/api/v2/media/list.aeds", headers=stack.auth_hdrs, prefix=b"AEDS")]

    def first_read(index: int) -> tuple[int, int]:
        path = f"/api/binary/article/{cold[index // CYCLE]}.aeds"
        status, _, _, raw = stack.req("GET", path, timeout=timeout)
        if status == 200 and not raw.startswith(b"AEDS"):
            raise ValueError("Invalid article")
        return status, len(raw)

    def churn(_: int) -> tuple[int, int]:
        status, _, _, raw = stack.req("GET", article, headers={"Connection": "close"}, timeout=timeout)
        if status == 200 and not raw.startswith(b"AEDS"):
            raise ValueError("Invalid article")
        return status, len(raw)

    # Space out the heavier operations instead of synchronizing them in a burst.
    cycle = reads * (CYCLE // len(reads))
    cycle[1] = Request("cold-first", "/", action=first_read)
    cycle[10] = Request("authoring", "/", action=lambda i: authoring(stack, i, timeout))
    cycle[25] = Request("churn", article, action=churn)
    cycle[40] = Request("export", EXPORT, headers=stack.auth_hdrs, prefix=b"PK\x03\x04")
    cycle[70] = Request("slow-export", EXPORT, action=lambda _: slow_export(stack, timeout))
    return cycle
