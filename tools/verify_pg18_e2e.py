#!/usr/bin/env python3
"""Host-side PostgreSQL 18 + HTTP/1.1 + AEDS v2 end-to-end verification for FsusBlogV3."""
from __future__ import annotations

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

    try:
        subprocess.run(
            [str(PG_BIN / "initdb"), "-D", str(pgdata), "-A", "trust", "-U", "postgres", "--encoding=UTF8", "--locale=C"],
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
        subprocess.run([str(PG_BIN / "pg_ctl"), "-D", str(pgdata), "-l", str(tmpdir / "pg.log"), "-w", "start"], check=True, capture_output=True)
        pg_started = True

        subprocess.run(
            [
                str(PG_BIN / "psql"),
                "-h", str(tmpdir),
                "-p", str(pg_port),
                "-U", "postgres",
                "-d", "postgres",
                "-c", "CREATE ROLE fsus_app WITH LOGIN PASSWORD 'Scram#V3!Secret99'; CREATE DATABASE fsusblog_v3 OWNER fsus_app;",
            ],
            check=True,
            capture_output=True,
        )
        (pgdata / "pg_hba.conf").write_text("local all all trust\nhost all all 127.0.0.1/32 scram-sha-256\n", encoding="utf-8")
        subprocess.run([str(PG_BIN / "pg_ctl"), "-D", str(pgdata), "reload"], check=True, capture_output=True)

        env = os.environ.copy()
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

        srv_proc = subprocess.Popen(
            [str(BIN_DIR / "fsusblog-server"), "--host", "127.0.0.1", "--port", str(http_port)],
            env=env,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )
        assert "Listening on" in srv_proc.stdout.readline()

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

        art_title = "FsusBlogV3 纯标准库 C++23 模块化特殊化引擎"
        art_body = "## 架构下探\n\n零外部依赖 C++23 模块引擎实测。\n"
        save_pay = struct.pack("<iq", 0, 0) + uuid.uuid4().bytes + aeds_text(art_title) + aeds_text(art_body)
        st, _, _, raw = http_req(http_port, "POST", "/api/v2/authoring/save.aeds", encode_aeds(32771, save_pay), auth_hdrs)
        assert st == 200
        art_id, cur_rev = struct.unpack_from("<iq", decode_aeds(raw)[1], 0)

        pub_pay = struct.pack("<iq", art_id, cur_rev) + uuid.uuid4().bytes + aeds_text(art_title) + aeds_text(art_body)
        st, _, _, raw = http_req(http_port, "POST", "/api/v2/authoring/publish.aeds", encode_aeds(32771, pub_pay), auth_hdrs)
        assert st == 200

        st, hdrs, _, raw = http_req(http_port, "GET", f"/api/binary/article/{art_id}.aeds")
        assert st == 200 and decode_aeds(raw)[0] == 2
        q_enc = urllib.parse.quote("引擎")
        st, _, _, raw = http_req(http_port, "GET", f"/api/v2/public/search.aeds?q={q_enc}")
        assert st == 200 and decode_aeds(raw)[0] == 33081

        png_bytes = make_tiny_png()
        st, _, _, raw = http_req(
            http_port,
            "POST",
            "/api/v2/media/upload.aeds?name=cover.png",
            png_bytes,
            {"Content-Type": "image/png", "Origin": origin, "Cookie": cookie_hdr, "X-Fsus-Client-Mutation-Id": str(uuid.uuid4())},
        )
        assert st == 200 and decode_aeds(raw)[0] == 32795

        print("PostgreSQL 18 + HTTP/1.1 + AEDS v2 E2E PASSED!")
        return 0
    finally:
        if srv_proc is not None and srv_proc.poll() is None:
            srv_proc.terminate()
            srv_proc.wait(timeout=5)
        if pg_started:
            subprocess.run([str(PG_BIN / "pg_ctl"), "-D", str(pgdata), "-m", "immediate", "stop"], capture_output=True)
        shutil.rmtree(tmpdir, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
