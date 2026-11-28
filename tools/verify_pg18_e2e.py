#!/usr/bin/env python3
"""Host-side PostgreSQL 18 + HTTP/1.1 + AEDS v2 end-to-end verification for FsusBlogV3."""
from __future__ import annotations

import concurrent.futures
import gzip
import http.client
import json
import os
import pathlib
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import urllib.parse
import uuid
import zlib

REPO = pathlib.Path(__file__).resolve().parent.parent
BIN_DIR = REPO / "build" / "bin"
PG_BIN = pathlib.Path(os.environ.get("PG_BIN", "/opt/homebrew/opt/postgresql@18/bin"))


def crc16_aeds(data: bytes) -> int:
    crc = 0xFFFF
    for b in data:
        crc ^= b
        for _ in range(8):
            crc = ((crc >> 1) ^ 0xA001) if (crc & 1) else (crc >> 1)
    return crc & 0xFFFF


def encode_aeds(frame_type: int, payload: bytes) -> bytes:
    hdr = struct.pack("<IBBHHIH", 0x53444541, 2, 16, 0, frame_type, len(payload), crc16_aeds(payload))
    return hdr + payload


def decode_aeds(raw: bytes) -> tuple[int, bytes]:
    assert len(raw) >= 16, f"Frame too short: {len(raw)}"
    magic, ver, sz, flags, ftype, plen, crc = struct.unpack("<IBBHHIH", raw[:16])
    assert magic == 0x53444541 and ver == 2 and sz == 16 and flags == 0
    payload = raw[16:]
    assert len(payload) == plen and crc16_aeds(payload) == crc
    return ftype, payload


def aeds_text(s: str) -> bytes:
    b = s.encode("utf-8")
    return struct.pack("<i", len(b)) + b


def free_tcp_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def make_tiny_png() -> bytes:
    def chunk(tag: bytes, body: bytes) -> bytes:
        return struct.pack(">I", len(body)) + tag + body + struct.pack(">I", zlib.crc32(tag + body) & 0xFFFFFFFF)

    ihdr = struct.pack(">IIBBBBB", 2, 2, 8, 6, 0, 0, 0)
    raw_rows = (b"\x00" + b"\x10\x20\x30\xff" * 2) * 2
    return b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", ihdr) + chunk(b"IDAT", zlib.compress(raw_rows)) + chunk(b"IEND", b"")


def http_req(
    port: int,
    method: str,
    path: str,
    body: bytes | None = None,
    headers: dict[str, str] | None = None,
) -> tuple[int, dict[str, str], list[str], bytes]:
    conn = http.client.HTTPConnection("127.0.0.1", port, timeout=10)
    hdrs = dict(headers or {})
    if body is not None and "Content-Length" not in hdrs:
        hdrs["Content-Length"] = str(len(body))
    conn.request(method, path, body=body, headers=hdrs)
    resp = conn.getresponse()
    data = resp.read()
    out_headers, set_cookies = {}, []
    for k, v in resp.getheaders():
        if k.lower() == "set-cookie":
            set_cookies.append(v)
        out_headers[k.lower()] = v
    conn.close()
    return resp.status, out_headers, set_cookies, data


def main() -> int:
    tmpdir = pathlib.Path(tempfile.mkdtemp(prefix="fsusv3_", dir="/tmp"))
    pgdata = tmpdir / "pg"
    data_dir = tmpdir / "data"
    data_dir.mkdir(parents=True, exist_ok=True)
    pg_port = free_tcp_port()
    srv_proc = None
    pg_started = False

    pg_env = os.environ.copy()
    pg_env["LC_ALL"] = "C"

    try:
        subprocess.run(
            [str(PG_BIN / "initdb"), "-D", str(pgdata), "-A", "trust", "-U", "postgres", "--encoding=UTF8", "--locale=C"],
            env=pg_env,
            check=True,
            capture_output=True,
        )
        with (pgdata / "postgresql.conf").open("a", encoding="utf-8") as f:
            f.write(
                f"\nlisten_addresses = '127.0.0.1'\n"
                f"port = {pg_port}\n"
                f"unix_socket_directories = '{tmpdir}'\n"
                f"password_encryption = 'scram-sha-256'\n"
            )
        subprocess.run(
            [str(PG_BIN / "pg_ctl"), "-D", str(pgdata), "-l", str(tmpdir / "pg.log"), "-w", "start"],
            env=pg_env,
            check=True,
            capture_output=True,
        )
        pg_started = True

        subprocess.run(
            [
                str(PG_BIN / "psql"),
                "-h", str(tmpdir),
                "-p", str(pg_port),
                "-U", "postgres",
                "-d", "postgres",
                "-c", "CREATE ROLE fsus_app WITH LOGIN PASSWORD 'Scram#V3!Secret99';",
                "-c", "CREATE DATABASE fsusblog_v3 OWNER fsus_app;",
            ],
            env=pg_env,
            check=True,
            capture_output=True,
        )
        (pgdata / "pg_hba.conf").write_text("local all all trust\nhost all all 127.0.0.1/32 scram-sha-256\n", encoding="utf-8")
        subprocess.run([str(PG_BIN / "pg_ctl"), "-D", str(pgdata), "reload"], env=pg_env, check=True, capture_output=True)

        env = pg_env.copy()
        env["FSUSBLOG_DB"] = f"Host=127.0.0.1;Port={pg_port};Database=fsusblog_v3;Username=fsus_app;Password=Scram#V3!Secret99"
        for line in subprocess.run([str(BIN_DIR / "fsusblog-cli"), "init-secrets"], env=env, check=True, capture_output=True, text=True).stdout.strip().splitlines():
            k, v = line.split("=", 1)
            env[k] = v

        plan_path = tmpdir / "plan.json"
        subprocess.run([str(BIN_DIR / "fsusblog-cli"), "plan", str(plan_path)], env=env, check=True, capture_output=True, text=True)
        apply_out = json.loads(subprocess.run([str(BIN_DIR / "fsusblog-cli"), "apply", str(plan_path)], env=env, check=True, capture_output=True, text=True).stdout)
        assert apply_out["applied"] is True and apply_out["tableCount"] == 154

        op_out = json.loads(subprocess.run([str(BIN_DIR / "fsusblog-cli"), "operator", "lyuao"], env=env, check=True, capture_output=True, text=True).stdout)
        http_port = free_tcp_port()
        origin = f"{'http'}://127.0.0.1:{http_port}"
        env["FSUSBLOG_PUBLIC_ORIGIN"] = origin
        env["FSUSBLOG_ADMIN_ORIGIN"] = origin
        env["FSUSBLOG_DATA_DIR"] = str(data_dir)
        env["FSUSBLOG_ARTICLE_READ_PROOF"] = "1"
        env["FSUSBLOG_SITE_TRAFFIC"] = "1"
        env["FSUSBLOG_SITE_TRAFFIC_COLLECT"] = "1"

        srv_proc = subprocess.Popen(
            [str(BIN_DIR / "fsusblog-server"), "--host", "127.0.0.1", "--port", str(http_port)],
            env=env,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )
        assert "Listening on" in srv_proc.stdout.readline()

        # 1. Operator Sign-In
        st, _, cookies, raw = http_req(
            http_port,
            "POST",
            "/api/v2/identity/sign-in.aeds",
            encode_aeds(32768, aeds_text(op_out["ticket"])),
            {"Content-Type": "application/octet-stream", "Origin": origin},
        )
        assert st == 200 and decode_aeds(raw)[0] == 32769
        cookie_hdr = "; ".join(c.split(";", 1)[0] for c in cookies)
        auth_hdrs = {"Content-Type": "application/octet-stream", "Origin": origin, "Cookie": cookie_hdr}

        # 2. Create Category + 3 Tags (exercises coalesced snapshot rebuild + binary PG decode)
        cat_pay = uuid.uuid4().bytes + aeds_text("系统内核") + aeds_text("底层性能优化")
        st, _, _, raw = http_req(http_port, "POST", "/api/v2/admin/identity/taxonomy/categories/create.aeds", encode_aeds(33058, cat_pay), auth_hdrs)
        assert st == 200 and decode_aeds(raw)[0] == 33059
        cat_id = struct.unpack_from("<i", decode_aeds(raw)[1], 0)[0]

        tag_ids = []
        for tname in ("C++23", "WAND", "PostgreSQL18"):
            tag_pay = uuid.uuid4().bytes + aeds_text(tname) + aeds_text("desc")
            st, _, _, raw = http_req(http_port, "POST", "/api/v2/admin/identity/taxonomy/tags/create.aeds", encode_aeds(33060, tag_pay), auth_hdrs)
            assert st == 200 and decode_aeds(raw)[0] == 32945
            tag_ids.append(struct.unpack_from("<i", decode_aeds(raw)[1], 0)[0])

        # 3. Save Draft + Batch unnest() TaxonomyAssignment + Publish Article #1
        art_title = "FsusBlogV3 纯标准库 C++23 模块化特殊化引擎"
        art_body = (
            "## 架构下探\n\n"
            + ("零外部依赖 C++23 模块引擎实测，融合 ARMv8 硬件加密、Block-Max WAND 检索与 PG18 二进制线协议。\n" * 8)
        )
        save_pay = struct.pack("<iq", 0, 0) + uuid.uuid4().bytes + aeds_text(art_title) + aeds_text(art_body)
        st, _, _, raw = http_req(http_port, "POST", "/api/v2/authoring/save.aeds", encode_aeds(32771, save_pay), auth_hdrs)
        assert st == 200
        art_id, cur_rev = struct.unpack_from("<iq", decode_aeds(raw)[1], 0)

        tax_pay = struct.pack("<iq", art_id, cur_rev) + uuid.uuid4().bytes + struct.pack("<ii", cat_id, len(tag_ids)) + struct.pack(f"<{len(tag_ids)}i", *tag_ids)
        st, _, _, raw = http_req(http_port, "POST", "/api/v2/authoring/taxonomy/assign.aeds", encode_aeds(32791, tax_pay), auth_hdrs)
        assert st == 200
        cur_rev = struct.unpack_from("<iq", decode_aeds(raw)[1], 0)[1]

        pub_pay = struct.pack("<iq", art_id, cur_rev) + uuid.uuid4().bytes + aeds_text(art_title) + aeds_text(art_body)
        st, _, _, raw = http_req(http_port, "POST", "/api/v2/authoring/publish.aeds", encode_aeds(32771, pub_pay), auth_hdrs)
        assert st == 200

        # 4. ArticleDetail raw + Precompressed Gzip Negotiation bit-exact parity
        st, hdrs, _, raw_det = http_req(http_port, "GET", f"/api/binary/article/{art_id}.aeds")
        assert st == 200 and decode_aeds(raw_det)[0] == 2
        st, gz_hdrs, _, gz_det = http_req(http_port, "GET", f"/api/binary/article/{art_id}.aeds", headers={"Accept-Encoding": "gzip"})
        assert st == 200 and gz_hdrs.get("content-encoding") == "gzip" and "accept-encoding" in gz_hdrs.get("vary", "").lower()
        assert gzip.decompress(gz_det) == raw_det, "Precompressed Gzip ArticleDetail must decompress bit-exact!"

        # 5. Record FSPK v4 ETag #1, then publish Article #2 (triggers LSM incremental rebuild + FSPT v4 delta!)
        st, corp1_hdrs, _, corp1 = http_req(http_port, "GET", "/api/v2/public/search-corpus")
        assert st == 200 and "etag" in corp1_hdrs and len(corp1) > 64
        etag1 = corp1_hdrs["etag"]

        art2_title = "Block-Max WAND 与 PostgreSQL 18 批量查询实战"
        art2_body = "## 检索加速\n\n通过 64-doc 块剪枝与窗口函数消除 N+1 往返。\n"
        save2 = struct.pack("<iq", 0, 0) + uuid.uuid4().bytes + aeds_text(art2_title) + aeds_text(art2_body)
        st, _, _, raw = http_req(http_port, "POST", "/api/v2/authoring/save.aeds", encode_aeds(32771, save2), auth_hdrs)
        assert st == 200
        art2_id, rev2 = struct.unpack_from("<iq", decode_aeds(raw)[1], 0)
        tax2 = struct.pack("<iq", art2_id, rev2) + uuid.uuid4().bytes + struct.pack("<ii", cat_id, 1) + struct.pack("<i", tag_ids[0])
        st, _, _, raw = http_req(http_port, "POST", "/api/v2/authoring/taxonomy/assign.aeds", encode_aeds(32791, tax2), auth_hdrs)
        assert st == 200
        rev2 = struct.unpack_from("<iq", decode_aeds(raw)[1], 0)[1]
        pub2 = struct.pack("<iq", art2_id, rev2) + uuid.uuid4().bytes + aeds_text(art2_title) + aeds_text(art2_body)
        st, _, _, raw = http_req(http_port, "POST", "/api/v2/authoring/publish.aeds", encode_aeds(32771, pub2), auth_hdrs)
        assert st == 200

        # Verify updated search corpus + 304 Not Modified + FSPT v4 header support
        st, corp2_hdrs, _, corp2 = http_req(http_port, "GET", "/api/v2/public/search-corpus")
        assert st == 200 and corp2_hdrs["etag"] != etag1
        st, _, _, _ = http_req(http_port, "GET", "/api/v2/public/search-corpus", headers={"If-None-Match": corp2_hdrs["etag"]})
        assert st == 304

        # 6. Pre-encoded Zero-Copy Projections: Home10, Archive10, Hot(5 & 10), RelatedReading, Categories, Tags, SearchV2
        for path, expected_ftype in [
            ("/api/binary/article/list/home/1/10.aeds", 1),
            ("/api/binary/article/list/archive/1/10.aeds", 1),
            ("/api/binary/article/hot/5.aeds", 3),
            ("/api/binary/article/hot/10.aeds", 3),
            (f"/api/binary/article/{art_id}/related.aeds", 27),
            ("/api/binary/category", 9),
            ("/api/binary/tag", 10),
        ]:
            st, _, _, raw = http_req(http_port, "GET", path)
            assert st == 200 and decode_aeds(raw)[0] == expected_ftype, f"Failed {path}: status={st}"

        q_enc = urllib.parse.quote("引擎")
        st, _, _, raw = http_req(http_port, "GET", f"/api/v2/public/search.aeds?q={q_enc}")
        assert st == 200 and decode_aeds(raw)[0] == 33081

        # 7. Anti-N+1 CommentRoots Batched Window-Function Query (3 roots + 4 replies on root #1 -> caps at 3 + has_more)
        seed_sql = f"""
        INSERT INTO public.comment
          (article_id, id, parent_id, root_id, parent_depth, reply_to_id, depth, moderation_status, deleted,
           body, author_mode, display_name, display_language, created_at)
        VALUES
          ({art_id}, 101, NULL, 101, NULL, NULL, 0, 1, false, 'Root comment 1', 3, 'Alice', 'zh-CN', pg_catalog.clock_timestamp()),
          ({art_id}, 102, NULL, 102, NULL, NULL, 0, 1, false, 'Root comment 2', 3, 'Bob', 'zh-CN', pg_catalog.clock_timestamp()),
          ({art_id}, 103, NULL, 103, NULL, NULL, 0, 1, false, 'Root comment 3', 3, 'Carol', 'zh-CN', pg_catalog.clock_timestamp()),
          ({art_id}, 201, 101, 101, 0, 101, 1, 1, false, 'Reply 1', 3, 'Replier', 'zh-CN', pg_catalog.clock_timestamp()),
          ({art_id}, 202, 101, 101, 0, 101, 1, 1, false, 'Reply 2', 3, 'Replier', 'zh-CN', pg_catalog.clock_timestamp()),
          ({art_id}, 203, 101, 101, 0, 101, 1, 1, false, 'Reply 3', 3, 'Replier', 'zh-CN', pg_catalog.clock_timestamp()),
          ({art_id}, 204, 101, 101, 0, 101, 1, 1, false, 'Reply 4', 3, 'Replier', 'zh-CN', pg_catalog.clock_timestamp());
        """
        subprocess.run(
            [str(PG_BIN / "psql"), "-h", str(tmpdir), "-p", str(pg_port), "-U", "fsus_app", "-d", "fsusblog_v3", "-v", "ON_ERROR_STOP=1", "-c", seed_sql],
            env={**pg_env, "PGPASSWORD": "Scram#V3!Secret99"},
            check=True,
            capture_output=True,
        )
        st, _, _, raw = http_req(http_port, "GET", f"/api/binary/comment/{art_id}")
        assert st == 200
        ctype, cpay = decode_aeds(raw)
        assert ctype == 208 and b"Root comment 1" in cpay and b"Reply 1" in cpay and b"Reply 3" in cpay and b"Reply 4" not in cpay, \
            f"Anti-N+1 batched CommentRoots must return top 3 replies and cap 4th with has_more_children (got ftype={ctype})"

        # 8. Private Media Upload
        png_bytes = make_tiny_png()
        st, _, _, raw = http_req(
            http_port,
            "POST",
            "/api/v2/media/upload.aeds?name=cover.png",
            png_bytes,
            {"Content-Type": "image/png", "Origin": origin, "Cookie": cookie_hdr, "X-Fsus-Client-Mutation-Id": str(uuid.uuid4())},
        )
        assert st == 200 and decode_aeds(raw)[0] == 32795

        # 9. Concurrent 32-Request Burst across Reactor Fast-Path & Search Cache
        def burst_worker(i: int) -> None:
            p = f"/api/binary/article/{art_id}.aeds" if (i % 3 == 0) else (
                "/api/binary/article/hot/10.aeds" if (i % 3 == 1) else f"/api/v2/public/search.aeds?q={q_enc}"
            )
            s, h, _, body = http_req(http_port, "GET", p, headers={"Accept-Encoding": "gzip"})
            assert s == 200
            dec = gzip.decompress(body) if h.get("content-encoding") == "gzip" else body
            decode_aeds(dec)

        with concurrent.futures.ThreadPoolExecutor(max_workers=8) as ex:
            list(ex.map(burst_worker, range(32)))

        # 10. SessionProjection Cache Hit + Instantaneous Revocation on Sign-Out
        st, _, _, _ = http_req(http_port, "GET", "/api/v2/authoring/session.aeds", headers={"Cookie": cookie_hdr})
        assert st == 200
        st, _, _, _ = http_req(http_port, "GET", "/api/v2/authoring/session.aeds", headers={"Cookie": cookie_hdr})
        assert st == 200
        st, _, _, _ = http_req(http_port, "POST", "/api/v2/admin/identity/sign-out.aeds", b"", {"Origin": origin, "Cookie": cookie_hdr})
        assert st == 200
        st, _, _, _ = http_req(http_port, "GET", "/api/v2/authoring/session.aeds", headers={"Cookie": cookie_hdr})
        assert st == 401, f"Revoked session must fail immediately (no stale cache window), got {st}"

        print("PostgreSQL 18 + HTTP/1.1 + AEDS v2 Full E2E (Gzip, unnest, LSM, CommentRoots Anti-N+1, 32x Burst, Session Eviction) PASSED!")
        return 0
    finally:
        if srv_proc is not None and srv_proc.poll() is None:
            srv_proc.terminate()
            srv_proc.wait(timeout=5)
        if pg_started:
            subprocess.run([str(PG_BIN / "pg_ctl"), "-D", str(pgdata), "-m", "immediate", "stop"], env=pg_env, capture_output=True)
        shutil.rmtree(tmpdir, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
