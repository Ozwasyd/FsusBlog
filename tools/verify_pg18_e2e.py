#!/usr/bin/env python3
"""Host-side PostgreSQL 18 + HTTP/1.1 + AEDS v2 + WebAuthn P-256 end-to-end verification for FsusBlogV3."""
from __future__ import annotations

import base64
import concurrent.futures
import datetime
import email.utils
import gzip
import hashlib
import http.client
import io
import json
import os
import pathlib
import secrets
import shutil
import socket
import sqlite3
import struct
import subprocess
import sys
import tempfile
import time
import urllib.parse
import uuid
import xml.etree.ElementTree as ET
import zipfile
import zlib

REPO = pathlib.Path(__file__).resolve().parent.parent
BIN_DIR = REPO / "build" / "bin"
PG_BIN = pathlib.Path(os.environ.get("PG_BIN", "/opt/homebrew/opt/postgresql@18/bin"))

# ---------------------------------------------------------------------------
# Pure-Python NIST P-256 + DER + CBOR WebAuthn Software Authenticator
# ---------------------------------------------------------------------------
P256_P = 0xFFFFFFFF00000001000000000000000000000000FFFFFFFFFFFFFFFFFFFFFFFF
P256_A = P256_P - 3
P256_N = 0xFFFFFFFF00000000FFFFFFFFFFFFFFFFBCE6FAADA7179E84F3B9CAC2FC632551
P256_GX = 0x6B17D1F2E12C4247F8BCE6E563A440F277037D812DEB33A0F4A13945D898C296
P256_GY = 0x4FE342E2FE1A7F9B8EE7EB4A7C0F9E162BCE33576B315ECECBB6406837BF51F5


def _p256_add(p1: tuple[int, int] | None, p2: tuple[int, int] | None) -> tuple[int, int] | None:
    if p1 is None:
        return p2
    if p2 is None:
        return p1
    x1, y1 = p1
    x2, y2 = p2
    if x1 == x2:
        if (y1 + y2) % P256_P == 0:
            return None
        lam = ((3 * x1 * x1 + P256_A) * pow(2 * y1, -1, P256_P)) % P256_P
    else:
        lam = ((y2 - y1) * pow(x2 - x1, -1, P256_P)) % P256_P
    x3 = (lam * lam - x1 - x2) % P256_P
    y3 = (lam * (x1 - x3) - y1) % P256_P
    return (x3, y3)


def _p256_mul(k: int, pt: tuple[int, int] = (P256_GX, P256_GY)) -> tuple[int, int]:
    res = None
    addend: tuple[int, int] | None = pt
    while k > 0:
        if k & 1:
            res = _p256_add(res, addend)
        addend = _p256_add(addend, addend)
        k >>= 1
    assert res is not None
    return res


def _der_int(v: int) -> bytes:
    b = v.to_bytes((v.bit_length() + 7) // 8 or 1, "big")
    if b[0] & 0x80:
        b = b"\x00" + b
    return bytes([0x02, len(b)]) + b


def _p256_sign_der(priv: int, msg: bytes) -> bytes:
    z = int.from_bytes(hashlib.sha256(msg).digest(), "big") % P256_N
    while True:
        k = secrets.randbelow(P256_N - 1) + 1
        rx, _ = _p256_mul(k)
        r = rx % P256_N
        if r == 0:
            continue
        s = (pow(k, -1, P256_N) * (z + r * priv)) % P256_N
        if s == 0:
            continue
        if s > P256_N // 2:
            s = P256_N - s
        body = _der_int(r) + _der_int(s)
        return bytes([0x30, len(body)]) + body


def _cbor_head(major: int, val: int) -> bytes:
    if val < 24:
        return bytes([(major << 5) | val])
    if val < 256:
        return bytes([(major << 5) | 24, val])
    if val < 65536:
        return bytes([(major << 5) | 25]) + struct.pack(">H", val)
    return bytes([(major << 5) | 26]) + struct.pack(">I", val)


def _cbor_int(v: int) -> bytes:
    return _cbor_head(0, v) if v >= 0 else _cbor_head(1, -1 - v)


def _cbor_bytes(b: bytes) -> bytes:
    return _cbor_head(2, len(b)) + b


def _cbor_text(s: str) -> bytes:
    b = s.encode("utf-8")
    return _cbor_head(3, len(b)) + b


def b64u(b: bytes) -> str:
    return base64.urlsafe_b64encode(b).rstrip(b"=").decode("ascii")


class SoftPasskey:
    """Minimal FIDO2/WebAuthn ES256 software authenticator."""

    def __init__(self, rp_id: str, origin: str) -> None:
        self.rp_id = rp_id
        self.origin = origin
        self.priv = secrets.randbelow(P256_N - 1) + 1
        self.pub_x, self.pub_y = _p256_mul(self.priv)
        self.cred_id = secrets.token_bytes(32)
        self.user_handle: bytes = b""
        self.sign_count = 0

    def cose_public_key(self) -> bytes:
        # {1: 2 (EC2), 3: -7 (ES256), -1: 1 (P-256), -2: x, -3: y}
        return (
            _cbor_head(5, 5)
            + _cbor_int(1) + _cbor_int(2)
            + _cbor_int(3) + _cbor_int(-7)
            + _cbor_int(-1) + _cbor_int(1)
            + _cbor_int(-2) + _cbor_bytes(self.pub_x.to_bytes(32, "big"))
            + _cbor_int(-3) + _cbor_bytes(self.pub_y.to_bytes(32, "big"))
        )

    def make_registration(self, state_token: str, challenge: bytes, user_handle: bytes) -> bytes:
        self.user_handle = user_handle
        client_data = json.dumps(
            {"type": "webauthn.create", "challenge": b64u(challenge), "origin": self.origin, "crossOrigin": False},
            separators=(",", ":"),
        ).encode("utf-8")
        rp_hash = hashlib.sha256(self.rp_id.encode("utf-8")).digest()
        flags = 0x01 | 0x04 | 0x40  # UP | UV | AT
        auth_data = (
            rp_hash
            + bytes([flags])
            + struct.pack(">I", self.sign_count)
            + (b"\x00" * 16)
            + struct.pack(">H", len(self.cred_id))
            + self.cred_id
            + self.cose_public_key()
        )
        att_obj = (
            _cbor_head(5, 3)
            + _cbor_text("fmt") + _cbor_text("none")
            + _cbor_text("attStmt") + _cbor_head(5, 0)
            + _cbor_text("authData") + _cbor_bytes(auth_data)
        )
        return encode_passkey_register_complete(state_token, b64u(self.cred_id).encode("ascii"), self.cred_id, client_data, att_obj)

    def make_assertion(
        self, state_token: str, challenge: bytes, *, remember_me: bool = False, discoverable: bool = True
    ) -> bytes:
        self.sign_count += 1
        client_data = json.dumps(
            {"type": "webauthn.get", "challenge": b64u(challenge), "origin": self.origin, "crossOrigin": False},
            separators=(",", ":"),
        ).encode("utf-8")
        rp_hash = hashlib.sha256(self.rp_id.encode("utf-8")).digest()
        flags = 0x01 | 0x04  # UP | UV
        auth_data = rp_hash + bytes([flags]) + struct.pack(">I", self.sign_count)
        sig = _p256_sign_der(self.priv, auth_data + hashlib.sha256(client_data).digest())
        return encode_passkey_login_complete(
            state_token,
            b64u(self.cred_id).encode("ascii"),
            self.cred_id,
            client_data,
            auth_data,
            sig,
            user_handle=self.user_handle if discoverable else None,
            remember_me=remember_me,
        )


# ---------------------------------------------------------------------------
# AEDS v2 Wire Codecs
# ---------------------------------------------------------------------------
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


def decode_passkey_register_begin(raw: bytes) -> tuple[str, str, bytes, bytes]:
    ftype, pay = decode_aeds(raw)
    assert ftype == 63, f"Expected PasskeyRegisterBegin(63), got {ftype}"
    cose_cnt, excl_cnt = struct.unpack_from("<ii", pay, 8)
    state_tok = pay[36:79].decode("ascii")
    blob_off = 148 + cose_cnt * 8 + excl_cnt * 20 + 4
    blob = pay[blob_off:]

    def rd(idx: int) -> bytes:
        off, ln = struct.unpack_from("<ii", pay, 100 + idx * 8)
        return blob[off : off + ln]

    rp_id = rd(0).decode("utf-8")
    user_handle = rd(4)
    challenge = rd(5)
    return state_tok, rp_id, user_handle, challenge


def decode_passkey_login_begin(raw: bytes) -> tuple[str, str, bytes]:
    ftype, pay = decode_aeds(raw)
    assert ftype == 64, f"Expected PasskeyLoginBegin(64), got {ftype}"
    allow_cnt = struct.unpack_from("<i", pay, 8)[0]
    state_tok = pay[20:63].decode("ascii")
    blob_off = 100 + allow_cnt * 20 + 4
    blob = pay[blob_off:]
    rp_off, rp_ln = struct.unpack_from("<ii", pay, 84)
    ch_off, ch_ln = struct.unpack_from("<ii", pay, 92)
    return state_tok, blob[rp_off : rp_off + rp_ln].decode("utf-8"), blob[ch_off : ch_off + ch_ln]


def encode_passkey_register_complete(
    state_tok: str, cred_id_txt: bytes, raw_id: bytes, client_data: bytes, att_obj: bytes
) -> bytes:
    fields = [cred_id_txt, raw_id, client_data, att_obj, b"", b""]
    meta = bytearray(120)
    meta[8 : 8 + 43] = state_tok.encode("ascii")
    blob = bytearray()
    for i, f in enumerate(fields):
        struct.pack_into("<ii", meta, 72 + i * 8, len(blob), len(f))
        blob.extend(f)
    return encode_aeds(66, bytes(meta) + struct.pack("<i", len(blob)) + bytes(blob))


def encode_passkey_login_complete(
    state_tok: str,
    cred_id_txt: bytes,
    raw_id: bytes,
    client_data: bytes,
    auth_data: bytes,
    sig: bytes,
    *,
    user_handle: bytes | None = None,
    remember_me: bool = False,
) -> bytes:
    fields = [cred_id_txt, raw_id, client_data, auth_data, sig, user_handle or b""]
    meta = bytearray(120)
    meta[0] = 1 if remember_me else 0
    meta[1] = 1 if user_handle else 0
    meta[8 : 8 + 43] = state_tok.encode("ascii")
    blob = bytearray()
    for i, f in enumerate(fields):
        struct.pack_into("<ii", meta, 72 + i * 8, len(blob), len(f))
        blob.extend(f)
    return encode_aeds(67, bytes(meta) + struct.pack("<i", len(blob)) + bytes(blob))


def decode_mfa_challenge_result_proof(raw: bytes) -> str:
    ftype, pay = decode_aeds(raw)
    assert ftype == 51, f"Expected MfaChallengeResult(51), got {ftype}"
    assert pay[4] == 1, "Expected verified=1 in MfaChallengeResult"
    proof_raw = pay[168:296]
    return proof_raw.split(b"\x00", 1)[0].decode("ascii")


def solve_pow_challenge(raw: bytes) -> str:
    ftype, pay = decode_aeds(raw)
    assert ftype == 30, f"Expected PowChallenge(30), got {ftype}"
    salt = pay[0:64].split(b"\x00", 1)[0].decode("ascii")
    diff = struct.unpack_from("<i", pay, 64)[0]
    ts_ms = struct.unpack_from("<q", pay, 68)[0]
    sig = pay[76:204].split(b"\x00", 1)[0].decode("ascii")
    client_nonce = "0123456789abcdef0123456789abcdef"
    full_bytes, rem_bits = divmod(diff, 8)
    mask = (0xFF << (8 - rem_bits)) & 0xFF
    nonce_i = 0
    while True:
        nonce = str(nonce_i)
        d = hashlib.sha256(f"{salt}:{nonce}:{client_nonce}".encode("utf-8")).digest()
        if all(d[j] == 0 for j in range(full_bytes)) and (rem_bits == 0 or (d[full_bytes] & mask) == 0):
            break
        nonce_i += 1

    def u16_str(s: str) -> bytes:
        b = s.encode("utf-8")
        return struct.pack("<H", len(b)) + b

    proof_raw = b"FPOW\x01" + struct.pack("<iq", diff, ts_ms) + u16_str(salt) + u16_str(nonce) + u16_str(sig) + u16_str(client_nonce)
    return base64.b64encode(proof_raw).decode("ascii")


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


def parse_cookie_jar(jar: dict[str, str], set_cookies: list[str]) -> None:
    for sc in set_cookies:
        pair = sc.split(";", 1)[0]
        if "=" not in pair:
            continue
        k, v = pair.split("=", 1)
        if "max-age=0" in sc.lower() or not v:
            jar.pop(k, None)
        else:
            jar[k] = v


def cookie_header(jar: dict[str, str]) -> str:
    return "; ".join(f"{k}={v}" for k, v in jar.items())


def verify_media_pool_contention(
    tmpdir: pathlib.Path, pg_port: int, pg_env: dict[str, str], http_port: int,
    auth_headers: dict[str, str], expected_body: bytes,
) -> None:
    path = "/api/v2/media/list.aeds"
    psql = [
        str(PG_BIN / "psql"), "-X", "-qAt", "-v", "ON_ERROR_STOP=1",
        "-h", str(tmpdir), "-p", str(pg_port), "-U", "postgres", "-d", "fsusblog_v3",
    ]
    with subprocess.Popen(psql, env=pg_env, text=True, stdin=subprocess.PIPE,
                          stdout=subprocess.PIPE, stderr=subprocess.PIPE) as blocker:
        assert blocker.stdin is not None and blocker.stdout is not None
        blocker.stdin.write("BEGIN; SET LOCAL lock_timeout='3s'; LOCK TABLE public.private_media IN ACCESS EXCLUSIVE MODE;\n")
        blocker.stdin.write("\\echo fixture-lock-ready\n")
        blocker.stdin.flush()
        assert blocker.stdout.readline().strip() == "fixture-lock-ready", "Could not hold fixture table lock"
        with concurrent.futures.ThreadPoolExecutor(max_workers=2) as callers:
            first = callers.submit(http_req, http_port, "GET", path, headers=auth_headers)
            try:
                observer = (
                    "SELECT EXISTS (SELECT 1 FROM pg_stat_activity "
                    "WHERE usename='fsus_app' AND wait_event_type='Lock' "
                    "AND query LIKE '%FROM public.private_media WHERE owner_id%')"
                )
                stop = time.monotonic() + 3
                while time.monotonic() < stop:
                    value = subprocess.check_output(psql + ["-c", observer], env=pg_env, text=True, timeout=2)
                    if value.strip() == "t":
                        break
                    time.sleep(0.025)
                else:
                    raise AssertionError("First authenticated media query never pinned the only pool slot")
                second = callers.submit(http_req, http_port, "GET", path, headers=auth_headers)
                rss, _, _, _ = http_req(http_port, "GET", "/feed/rss.xml")
                assert rss == 200 and not first.done(), "RSS must respond while the only slot remains pinned"
                status, headers, _, body = second.result(timeout=5)
                assert status == 503 and headers.get("retry-after") and decode_aeds(body)[0] > 0, (
                    f"Contended authenticated media list must return a retryable AEDS 503, got {status}")
                assert not first.done(), "First media request must still be blocked when the waiter times out"
            finally:
                blocker.stdin.write("ROLLBACK;\n\\q\n")
                blocker.stdin.flush()
                assert blocker.wait(timeout=5) == 0, "Fixture PostgreSQL session must release the lock"
            assert first.result(timeout=5)[3] == expected_body, "Pinned request must recover and preserve AEDS bytes"
    status, _, _, body = http_req(http_port, "GET", path, headers=auth_headers)
    assert status == 200 and body == expected_body, "New authenticated media request must succeed after release"
    print("Private media contention: retryable timeout, RSS available, exact AEDS recovery.")


def verify_shared_bulk_queue(
    tmpdir: pathlib.Path, pg_port: int, pg_env: dict[str, str], http_port: int, h2_port: int,
    auth_headers: dict[str, str],
) -> None:
    path = "/api/binary/author/content/export"
    psql = [str(PG_BIN / "psql"), "-X", "-qAt", "-v", "ON_ERROR_STOP=1",
            "-h", str(tmpdir), "-p", str(pg_port), "-U", "postgres", "-d", "fsusblog_v3"]
    curl_headers = [arg for item in auth_headers.items() for arg in ("-H", f"{item[0]}: {item[1]}")]

    def request(http2: bool = False, timeout: float = 8) -> tuple[int, bytes, bytes]:
        port = h2_port if http2 else http_port
        result = subprocess.run(
            ["curl", "--http2-prior-knowledge" if http2 else "--http1.1",
             "--silent", "--show-error", "--noproxy", "*", "--max-time", str(timeout),
             "--dump-header", "-", "--write-out", "%{http_code}", *curl_headers,
             f"http://127.0.0.1:{port}{path}"],
            capture_output=True, check=True, timeout=timeout + 1,
        )
        headers, body = result.stdout[:-3].split(b"\r\n\r\n", 1)
        return int(result.stdout[-3:]), headers.lower(), body

    def h2_frame(kind: int, flags: int, stream: int, payload: bytes = b"") -> bytes:
        return len(payload).to_bytes(3, "big") + bytes((kind, flags)) + struct.pack("!I", stream) + payload

    def hpack_string(value: str) -> bytes:
        raw = value.encode("ascii")
        n = len(raw)
        if n < 127:
            return bytes((n,)) + raw
        prefix = bytearray((127,))
        n -= 127
        while n >= 128:
            prefix.append((n & 127) | 128)
            n >>= 7
        prefix.append(n)
        return prefix + raw

    def read_exact(peer: socket.socket, size: int) -> bytes:
        out = bytearray()
        while len(out) < size:
            chunk = peer.recv(size - len(out))
            assert chunk, "HTTP/2 peer closed before PING acknowledgement"
            out.extend(chunk)
        return bytes(out)

    fields = [(":method", "GET"), (":scheme", "http"), (":authority", f"127.0.0.1:{h2_port}"), (":path", path)]
    fields += [(k.lower(), v) for k, v in auth_headers.items()]
    block = b"".join(b"\x00" + hpack_string(k) + hpack_string(v) for k, v in fields)

    raw_headers = "".join(f"{k}: {v}\r\n" for k, v in auth_headers.items())
    raw_request = (f"GET {path} HTTP/1.1\r\nHost: 127.0.0.1:{http_port}\r\n{raw_headers}\r\n").encode()
    with (subprocess.Popen(psql, env=pg_env, text=True, stdin=subprocess.PIPE,
                           stdout=subprocess.PIPE, stderr=subprocess.PIPE) as blocker,
          socket.create_connection(("127.0.0.1", http_port), timeout=3) as reset_h1,
          socket.create_connection(("127.0.0.1", http_port), timeout=3) as fin_h1):
        blocker.stdin.write("BEGIN; SET LOCAL lock_timeout='3s'; LOCK TABLE public.article IN ACCESS EXCLUSIVE MODE;\n")
        blocker.stdin.write("\\echo bulk-lock-ready\n")
        blocker.stdin.flush()
        assert blocker.stdout.readline().strip() == "bulk-lock-ready"
        with concurrent.futures.ThreadPoolExecutor(max_workers=9) as callers:
            active = [callers.submit(request, v) for v in (False, True, False)]
            try:
                observer = ("SELECT count(*) FROM pg_stat_activity WHERE usename='fsus_app' "
                            "AND wait_event_type='Lock' AND query LIKE 'SELECT a.id, a.title, a.body, a.published_revision%'")
                deadline = time.monotonic() + 3
                while time.monotonic() < deadline:
                    value = subprocess.check_output(psql + ["-c", observer], env=pg_env, text=True, timeout=2)
                    if int(value) == 3:
                        break
                    time.sleep(0.025)
                else:
                    raise AssertionError("Three mixed-protocol exports did not reach the shared workers")
                with socket.create_connection(("127.0.0.1", h2_port), timeout=2) as queued_h2:
                    queued_h2.sendall(b"PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n" +
                                      h2_frame(4, 0, 0) + h2_frame(1, 5, 1, block))
                    reset_h1.sendall(raw_request)
                    fin_h1.sendall(raw_request)
                    fin_h1.shutdown(socket.SHUT_WR)
                    waiting = [callers.submit(request, bool(i % 2)) for i in range(3)]
                    time.sleep(0.35)
                    for protocol in (False, True):
                        status, headers, _ = request(protocol, timeout=2)
                        assert status == 503 and b"retry-after: 1" in headers, (protocol, status, headers)
                    # An ACK to the following PING proves the preceding reset was processed.
                    ping = b"reset-ok"
                    queued_h2.sendall(h2_frame(3, 0, 1, struct.pack("!I", 8)) + h2_frame(6, 0, 0, ping))
                    for _ in range(8):
                        head = read_exact(queued_h2, 9)
                        payload = read_exact(queued_h2, int.from_bytes(head[:3], "big"))
                        assert int.from_bytes(head[5:], "big") == 0, "Reset stream unexpectedly received a result"
                        if head[3:5] == b"\x06\x01" and payload == ping:
                            break
                    else:
                        raise AssertionError("No PING ACK after cancelling the queued export")
                    replacement = callers.submit(request, False)
                    waiting.append(replacement)
                    time.sleep(0.15)
                    assert not replacement.done(), "HTTP/1.1 did not reclaim the reset HTTP/2 slot"
                    status, headers, _ = request(True, timeout=2)
                    assert status == 503 and b"retry-after: 1" in headers
                reset_h1.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("ii", 1, 0))
                reset_h1.close()
                time.sleep(0.15)
                replacement = callers.submit(request, True)
                waiting.append(replacement)
                time.sleep(0.15)
                assert not replacement.done(), "HTTP/2 did not reclaim the reset HTTP/1.1 slot"
                status, headers, _ = request(False, timeout=2)
                assert status == 503 and b"retry-after: 1" in headers
                value = subprocess.check_output(psql + ["-c", observer], env=pg_env, text=True, timeout=2)
                assert int(value) == 3, "HTTP/2 did not share the HTTP/1.1 active-worker cap"
            finally:
                blocker.stdin.write("ROLLBACK;\n\\q\n")
                blocker.stdin.flush()
                assert blocker.wait(timeout=5) == 0
            half_closed = http.client.HTTPResponse(fin_h1)
            half_closed.begin()
            assert half_closed.status == 200 and half_closed.getheader("Connection") == "close"
            with zipfile.ZipFile(io.BytesIO(half_closed.read())) as archive:
                assert "manifest.json" in archive.namelist() and archive.testzip() is None
            for pending in active + waiting:
                status, _, data = pending.result(timeout=5)
                assert status == 200
                with zipfile.ZipFile(io.BytesIO(data)) as archive:
                    assert "manifest.json" in archive.namelist() and archive.testzip() is None
    for protocol in (False, True):
        assert request(protocol)[0] == 200
    print("Shared export lane: both resets free capacity and an HTTP/1.1 half-close still delivers the ZIP.")


def benchmark_mixed_arrivals(http_port: int, origin: str, article_id: int, auth: dict[str, str],
                             signing_key_path: pathlib.Path) -> None:
    from bench_http_arrivals import Request, run

    # Real, isolated service operations. Pre-create drafts; publish each exactly once.
    reads = [
        Request("rss", "/feed/rss.xml"),
        Request("article", f"/api/binary/article/{article_id}.aeds"),
        Request("private-media", "/api/v2/media/list.aeds", headers=auth),
    ]
    export = Request("export", "/api/binary/author/content/export", headers=auth)
    workload = []
    for index in range(5):
        title = aeds_text(f"Mixed arrival draft {index}")
        body = aeds_text("# Fixture\n\n" + "Isolated mixed-load test.\n" * 24)
        draft = struct.pack("<iq", 0, 0) + uuid.uuid4().bytes + title + body
        st, _, _, raw = http_req(http_port, "POST", "/api/v2/authoring/save.aeds", encode_aeds(32771, draft), auth)
        assert st == 200, f"Mixed arrival draft creation failed: {st}"
        new_id, revision = struct.unpack_from("<iq", decode_aeds(raw)[1])
        publish = struct.pack("<iq", new_id, revision) + uuid.uuid4().bytes + title + body
        workload.extend(reads * 9)
        workload.extend((Request("publish", "/api/v2/authoring/publish.aeds", method="POST",
                                 body=encode_aeds(32771, publish), headers=auth), export, reads[0]))

    # A fixed arrival schedule, not throughput chasing. No timing assertions in CI.
    result = run(origin, workload, rps=50, seconds=len(workload) / 50, workers=16, backlog=32)
    print("Mixed fixed arrivals: " + json.dumps(result, sort_keys=True), flush=True)
    assert result["total"]["scheduled"] == len(workload)
    assert result["total"]["ok"] == len(workload), "Unexpected responses in fixed-arrival smoke run"

    # A warm fingerprint cache must not bypass secure opening or change proof state.
    status, _, _, head_before = http_req(http_port, "GET", "/integrity/v2/log/head.json")
    assert status == 200
    draft_title, draft_body = aeds_text("Key permission recheck"), aeds_text("fixture")
    draft = struct.pack("<iq", 0, 0) + uuid.uuid4().bytes + draft_title + draft_body
    status, _, _, raw = http_req(http_port, "POST", "/api/v2/authoring/save.aeds", encode_aeds(32771, draft), auth)
    assert status == 200
    draft_id, revision = struct.unpack_from("<iq", decode_aeds(raw)[1])
    command = struct.pack("<iq", draft_id, revision) + uuid.uuid4().bytes + draft_title + draft_body
    signing_key_path.chmod(0o640)
    try:
        status, _, _, _ = http_req(http_port, "POST", "/api/v2/authoring/publish.aeds",
                                   encode_aeds(32771, command), auth)
        assert status == 500, f"Publishing with insecure key permissions must fail, got {status}"
    finally:
        signing_key_path.chmod(0o600)
    status, _, _, head_after = http_req(http_port, "GET", "/integrity/v2/log/head.json")
    assert status == 200 and head_before == head_after, "Failed publish advanced the signed log"
    status, _, _, _ = http_req(http_port, "POST", "/api/v2/authoring/publish.aeds", encode_aeds(32771, command), auth)
    assert status == 200, "Rollback must allow the identical command after restoring key permissions"
    print("Warm publication key: secure permissions rechecked; failed publish rolled back.", flush=True)


def probe_publish_head_contention(http_port, auth, sql, admin_sql):
    import threading

    def head():
        status, _, _, payload = http_req(http_port, "GET", "/integrity/v2/log/head.json")
        assert status == 200
        return json.loads(payload)

    before = head()
    n = 8
    tasks = []
    for i in range(n):
        title = aeds_text(f"Head contention fixture {i}")
        body = aeds_text("# Distinct drafts\n\nParallel transparency chain test.")
        draft = struct.pack("<iq", 0, 0) + uuid.uuid4().bytes + title + body
        st, _, _, raw = http_req(http_port, "POST", "/api/v2/authoring/save.aeds", encode_aeds(32771, draft), auth)
        assert st == 200, f"draft {i}: {st}"
        article, rev = struct.unpack_from("<iq", decode_aeds(raw)[1])
        idempotency = uuid.uuid4().bytes
        publish = struct.pack("<iq", article, rev) + idempotency + title + body
        tasks.append((article, encode_aeds(32771, publish)))
        if i == 0:
            stale = struct.pack("<iq", article, rev + 1) + idempotency + title + body
            st, _, _, _ = http_req(http_port, "POST", "/api/v2/authoring/publish.aeds", encode_aeds(32771, stale), auth)
            assert st == 409 and head() == before, f"stale revision changed log: HTTP {st}"

    barrier = threading.Barrier(n, timeout=5)
    def publish(task):
        article, payload = task
        barrier.wait()
        start = time.perf_counter()
        st, _, _, raw = http_req(http_port, "POST", "/api/v2/authoring/publish.aeds", payload, auth)
        end = time.perf_counter()
        assert st == 200, f"Concurrent publish {article}: {st} {raw[:160]!r}"
        return (start, end)
    with concurrent.futures.ThreadPoolExecutor(max_workers=n) as workers:
        sample = list(workers.map(publish, tasks))
    assert max(s for s,e in sample) < min(e for s,e in sample), "publish requests did not overlap"

    after = head()
    assert after["seq"] == before["seq"] + n
    rows = sql(
        "SELECT concat_ws('|', t.seq, p.article_id, encode(t.prev_sha256,'hex'), "
        "encode(t.receipt_sha256,'hex'), encode(t.entry_sha256,'hex')) "
        "FROM public.article_publication_transparency t JOIN public.article_publication p "
        "ON p.publication_id=t.publication_id "
        f"WHERE t.seq > {int(before['seq'])} ORDER BY t.seq"
    ).splitlines()
    assert len(rows) == n
    prev = before["entrySha256"]
    actual = set()
    for index, row in enumerate(rows, 1):
        seq, article, old, receipt, entry = row.split("|")
        assert int(seq) == before["seq"] + index and old == prev
        assert entry == hashlib.sha256(b"fsusblog:transparency-entry:v2" + bytes.fromhex(old + receipt)).hexdigest()
        actual.add(int(article))
        prev = entry
    assert actual == {article for article, payload in tasks} and prev == after["entrySha256"]

    for article, payload in tasks:
        st, _, _, raw = http_req(http_port, "GET", f"/api/binary/article/{article}.aeds")
        assert st == 200 and raw, f"article {article} is not immediately visible"
        st, _, _, _ = http_req(http_port, "POST", "/api/v2/authoring/publish.aeds", payload, auth)
        assert st == 200, f"command replay failed: {st}"
    assert head() == after, "idempotent replay advanced the head"
    # Break the last statement after the preceding proof and entry writes.
    title, body = aeds_text("Head write rollback fixture"), aeds_text("rollback fixture")
    draft = struct.pack("<iq", 0, 0) + uuid.uuid4().bytes + title + body
    st, _, _, raw = http_req(http_port, "POST", "/api/v2/authoring/save.aeds", encode_aeds(32771, draft), auth)
    assert st == 200
    article, rev = struct.unpack_from("<iq", decode_aeds(raw)[1])
    command = struct.pack("<iq", article, rev) + uuid.uuid4().bytes + title + body
    payload = encode_aeds(32771, command)
    head_table = "public.publication_transparency_head"
    constraint = "e2e_reject_transparency_head"
    admin_sql(f"ALTER TABLE {head_table} ADD CONSTRAINT {constraint} CHECK (seq != {int(after['seq']) + 1})")
    try:
        st, _, _, _ = http_req(http_port, "POST", "/api/v2/authoring/publish.aeds", payload, auth)
        assert st == 500 and head() == after, f"head write did not fail atomically: HTTP {st}"
        assert sql(f"SELECT count(*) FROM public.article_publication WHERE article_id={article}") == "0"
        assert sql(f"SELECT count(*) FROM public.article_publication_transparency WHERE seq > {int(after['seq'])}") == "0"
    finally:
        admin_sql(f"ALTER TABLE {head_table} DROP CONSTRAINT {constraint}")
    st, _, _, _ = http_req(http_port, "POST", "/api/v2/authoring/publish.aeds", payload, auth)
    assert st == 200 and head()["seq"] == after["seq"] + 1, "retry after rolled-back head write failed"
    print("Transparency head write failure: transaction rolled back, retry appended once.", flush=True)
    durations = sorted(round((e-s)*1000,2) for s,e in sample)
    print("Concurrent publication: " + json.dumps({"count": n,"durations_ms": durations,
          "wall_ms": round((max(e for s,e in sample)-min(s for s,e in sample))*1000,2)}), flush=True)


def probe_scheduled_head_batch(port, auth, sql, admin_sql, signing_key_path):
    def head():
        st, _, _, data = http_req(port, "GET", "/integrity/v2/log/head.json")
        assert st == 200
        return json.loads(data)

    prior = head()
    admin_sql("""
        CREATE TABLE public.e2e_head_writes (tx bigint NOT NULL, seq bigint NOT NULL);
        CREATE FUNCTION public.e2e_track_head() RETURNS trigger LANGUAGE plpgsql SECURITY DEFINER
        SET search_path = pg_catalog, public AS $$
        BEGIN
            INSERT INTO public.e2e_head_writes VALUES (txid_current(), NEW.seq);
            RETURN NEW;
        END
        $$;
        CREATE TRIGGER e2e_track_head AFTER UPDATE ON public.publication_transparency_head
        FOR EACH ROW EXECUTE FUNCTION public.e2e_track_head()
    """)
    ids = []
    plans = []
    for i in range(5):
        title, body = aeds_text(f"Scheduled batch fixture {i}"), aeds_text("Batch transparency fixture")
        draft = struct.pack("<iq", 0, 0) + uuid.uuid4().bytes + title + body
        st, _, _, raw = http_req(port, "POST", "/api/v2/authoring/save.aeds", encode_aeds(32771, draft), auth)
        assert st == 200
        aid, rev = struct.unpack_from("<iq", decode_aeds(raw)[1])
        due = int(time.time() * 1000) + 90_000
        plan = encode_aeds(32826, struct.pack("<iq", aid, rev) + uuid.uuid4().bytes + struct.pack("<q", due))
        st, _, _, raw = http_req(port, "POST", "/api/v2/authoring/schedule.aeds", plan, auth)
        assert st == 200 and decode_aeds(raw)[0] == 32825
        ids.append(aid)
        plans.append(plan)
    selection = ",".join(map(str,ids))
    assert head() == prior
    assert sql(f"SELECT count(*) FROM public.article_schedule WHERE article_id IN ({selection})") == "5"
    admin_sql(f"""
        CREATE SEQUENCE public.e2e_batch_failure_seen;
        CREATE FUNCTION public.e2e_reject_batch_head() RETURNS trigger LANGUAGE plpgsql SECURITY DEFINER
        SET search_path = pg_catalog, public AS $$
        BEGIN
            IF NEW.seq = {int(prior['seq']) + 5} THEN
                PERFORM nextval('public.e2e_batch_failure_seen');
                RAISE EXCEPTION 'scheduled head rollback fixture';
            END IF;
            RETURN NEW;
        END
        $$;
        CREATE TRIGGER e2e_reject_batch_head BEFORE UPDATE ON public.publication_transparency_head
        FOR EACH ROW EXECUTE FUNCTION public.e2e_reject_batch_head()
    """)
    try:
        admin_sql(f"UPDATE public.article_schedule SET due_at=pg_catalog.clock_timestamp() WHERE article_id IN ({selection})")
        deadline = time.monotonic() + 8
        while time.monotonic() < deadline:
            if admin_sql("SELECT is_called FROM public.e2e_batch_failure_seen") == "t":
                break
            time.sleep(0.06)
        else:
            raise AssertionError("scheduled publication did not exercise last head failure")
        assert head() == prior
        assert sql(f"SELECT count(*) FROM public.article_publication WHERE article_id IN ({selection})") == "0"
        assert sql(f"SELECT count(*) FROM public.article_schedule WHERE article_id IN ({selection})") == "5"
        assert admin_sql("SELECT count(*) FROM public.e2e_head_writes") == "0"
    finally:
        admin_sql("DROP TRIGGER e2e_reject_batch_head ON public.publication_transparency_head")
    print("Batch final-head failure: all five publications and preceding writes rolled back.", flush=True)
    start = time.monotonic()
    while time.monotonic()-start < 10:
        end_head = head()
        if end_head["seq"] == prior["seq"] + 5:
            break
        assert end_head==prior,"intermediate head visible before commit"
        time.sleep(0.06)
    else:
        raise AssertionError("scheduled batch did not append five entries")
    observed_ms = (time.monotonic()-start)*1000

    audits = admin_sql("SELECT concat_ws('|', tx, seq) FROM public.e2e_head_writes ORDER BY seq").splitlines()
    writes = [tuple(map(int,v.split("|"))) for v in audits]
    assert len({tx for tx,seq in writes})==1
    assert len(writes)==1, "established head should be written once per batch"
    assert writes[-1][1] == end_head["seq"]

    key = signing_key_path.read_bytes()
    if len(key)!=32:
        pos=key.index(b"\x02\x01\x01\x04\x20")+5
        key=key[pos:pos+32]
    public=_p256_mul(int.from_bytes(key,"big"))
    del key
    def check_sig(msg, hex_sig):
        assert isinstance(hex_sig,str) and len(hex_sig)==128
        r,s=int(hex_sig[:64],16),int(hex_sig[64:],16)
        assert 0<r<P256_N and 0<s<=P256_N//2
        w=pow(s,-1,P256_N)
        z=int.from_bytes(hashlib.sha256(msg.encode()).digest(),"big")
        xy=_p256_add(_p256_mul(z*w%P256_N),_p256_mul(r*w%P256_N,public))
        assert xy is not None and xy[0]%P256_N==r

    rows=sql(
        "SELECT concat_ws('|', t.seq, c.article_id, t.publication_id, c.revision, c.publication_no, f.origin, "
        "encode(c.content_sha256,'hex'), encode(c.policy_sha256,'hex'), encode(f.signature,'hex'), "
        "encode(t.prev_sha256,'hex'), encode(t.receipt_sha256,'hex'), encode(t.entry_sha256,'hex')) "
        "FROM public.article_publication_transparency t JOIN public.article_publication_proof f USING(publication_id) "
        "JOIN public.article_publication_canonical c USING(publication_id) "
        f"WHERE t.seq > {int(prior['seq'])} ORDER BY t.seq"
    ).splitlines()
    assert len(rows)==5
    previous=prior["entrySha256"]
    found=set()
    for i,line in enumerate(rows,1):
        seq,aid,pid,rev,count,origin,content,policy,sig,prev,receipt,entry=line.split("|")
        assert int(seq)==prior["seq"]+i and prev==previous
        payload=f"fsusblog:publication-proof:v2|{origin}|{aid}|{pid}|{rev}|{count}|{content}|{policy}"
        assert hashlib.sha256(payload.encode()).hexdigest()==receipt
        check_sig(payload,sig)
        assert hashlib.sha256(b"fsusblog:transparency-entry:v2"+bytes.fromhex(prev+receipt)).hexdigest()==entry
        previous=entry
        found.add(int(aid))
    assert found==set(ids) and previous==end_head["entrySha256"]
    check_sig(f"fsusblog:transparency-head:v2|{end_head['origin']}|{end_head['seq']}|{previous}",end_head["signatureHex"])
    for aid, plan in zip(ids,plans):
        deadline=time.monotonic()+5
        while time.monotonic()<deadline:
            st,_,_,_=http_req(port,"GET",f"/api/binary/article/{aid}.aeds")
            if st==200: break
            time.sleep(0.06)
        else: raise AssertionError("scheduled article not publicly visible")
        st,_,_,_=http_req(port,"POST","/api/v2/authoring/schedule.aeds",plan,auth)
        assert st==200 and head()==end_head
    assert sql(f"SELECT count(*) FROM public.article_schedule WHERE article_id IN ({selection})")=="0"
    print("Scheduled publication batch: "+json.dumps({"articles":5,"head_writes":len(writes),
          "committed_transactions":len({tx for tx,seq in writes}),"ready_to_observed_ms":round(observed_ms,1)}),flush=True)


def probe_scheduled_manual_interleave(port, auth, sql, admin_sql, psql, *, before_head):
    def head():
        st,_,_,raw=http_req(port,"GET","/integrity/v2/log/head.json")
        assert st==200
        return json.loads(raw)
    def make(i):
        title, body=aeds_text(f"Cross-transaction {i}"),aeds_text("Serialized head fixture")
        draft=struct.pack("<iq",0,0)+uuid.uuid4().bytes+title+body
        st,_,_,raw=http_req(port,"POST","/api/v2/authoring/save.aeds",encode_aeds(32771,draft),auth)
        assert st==200
        aid,rev=struct.unpack_from("<iq",decode_aeds(raw)[1])
        cmd=struct.pack("<iq",aid,rev)+uuid.uuid4().bytes
        return aid,cmd,encode_aeds(32771,cmd+title+body)

    prev=head()
    drafts=[make(i) for i in range(6)]
    for aid,cmd,body in drafts[:5]:
        plan=encode_aeds(32826,cmd+struct.pack("<q",int(time.time()*1000)+90_000))
        st,_,_,_=http_req(port,"POST","/api/v2/authoring/schedule.aeds",plan,auth)
        assert st==200
    ids=",".join(str(t[0]) for t in drafts[:5])
    table, operation, condition = (
        ("article_schedule", "DELETE", f"OLD.article_id IN ({ids})")
        if before_head else
        ("publication_transparency_head", "UPDATE", f"NEW.seq = {int(prev['seq'])+5}")
    )
    old_or_new = "OLD" if before_head else "NEW"
    admin_sql(f"""
        CREATE OR REPLACE FUNCTION public.e2e_pause_batch_head() RETURNS trigger LANGUAGE plpgsql SECURITY DEFINER
        SET search_path = pg_catalog, public AS $$
        BEGIN
            IF {condition} THEN
                PERFORM pg_advisory_xact_lock(741951, 2);
            END IF;
            RETURN {old_or_new};
        END
        $$;
        CREATE TRIGGER e2e_pause_batch_head BEFORE {operation} ON public.{table}
        FOR EACH ROW EXECUTE FUNCTION public.e2e_pause_batch_head()
    """)
    def wait_sql(query,timeout,reason):
        until=time.monotonic()+timeout
        while time.monotonic()<until:
            if admin_sql(query)=="t":return
            time.sleep(0.04)
        raise AssertionError(reason)
    with subprocess.Popen(psql + ["-XqAt"], text=True, stdin=subprocess.PIPE, stdout=subprocess.PIPE) as gate:
        assert gate.stdin is not None and gate.stdout is not None
        gate.stdin.write("SELECT pg_advisory_lock(741951,2);\n\\echo held-batch-head-gate\n")
        gate.stdin.flush()
        gate_ready=gate.stdout.readline().strip() or gate.stdout.readline().strip()
        assert gate_ready=="held-batch-head-gate", gate_ready
        try:
            admin_sql(f"UPDATE public.article_schedule SET due_at=pg_catalog.clock_timestamp() WHERE article_id IN ({ids})")
            wait_sql("SELECT EXISTS(SELECT FROM pg_locks WHERE locktype='advisory' AND classid=741951 AND objid=2 AND NOT granted)",
                     8, "background batch did not reach the test gate")
            with concurrent.futures.ThreadPoolExecutor(max_workers=1) as workers:
                manual=workers.submit(http_req,port,"POST","/api/v2/authoring/publish.aeds",drafts[5][2],auth)
                try:
                    if before_head:
                        st, _, _, _ = manual.result(timeout=5)
                        assert st == 200, st
                        assert head()["seq"] == prev["seq"] + 1
                        assert sql(f"SELECT count(*) FROM public.article_publication WHERE article_id IN ({ids})") == "0"
                    else:
                        wait_sql("SELECT EXISTS(SELECT FROM pg_stat_activity WHERE usename='fsus_app' AND wait_event_type='Lock' "
                                 "AND query LIKE 'SELECT seq, entry_sha256 FROM public.publication_transparency_head%FOR UPDATE')",
                                 4, "manual publication did not wait on the same head")
                        assert not manual.done() and head() == prev
                finally:
                    gate.stdin.write("SELECT pg_advisory_unlock(741951,2);\n\\q\n")
                    gate.stdin.flush()
                st,_,_,_=manual.result(timeout=8)
                assert st==200, st
        finally:
            if gate.poll() is None:
                gate.stdin.close()
            gate.wait(timeout=5)
    admin_sql(f"DROP TRIGGER e2e_pause_batch_head ON public.{table}")
    wait_sql(f"SELECT EXISTS(SELECT FROM public.publication_transparency_head WHERE seq = {int(prev['seq'])+6})",
             5, "scheduled/manual chain did not reach six entries")
    after = head()
    rows = sql(
        "SELECT p.article_id, encode(t.prev_sha256, 'hex'), encode(t.receipt_sha256, 'hex'), encode(t.entry_sha256, 'hex') "
        "FROM public.article_publication_transparency t JOIN public.article_publication p USING(publication_id) "
        f"WHERE t.seq > {int(prev['seq'])} ORDER BY t.seq"
    ).splitlines()
    order = []
    previous = prev["entrySha256"]
    for row in rows:
        aid, predecessor, receipt, entry = row.split("|")
        assert predecessor == previous
        assert hashlib.sha256(b"fsusblog:transparency-entry:v2" + bytes.fromhex(predecessor + receipt)).hexdigest() == entry
        previous = entry
        order.append(int(aid))
    assert len(order) == 6 and previous == after["entrySha256"]
    scheduled, manual = (order[1:], order[0]) if before_head else (order[:5], order[-1])
    assert set(scheduled) == {v[0] for v in drafts[:5]} and manual == drafts[5][0], order
    print(f"Scheduled/manual transparency ordering verified (gate before head: {before_head}).", flush=True)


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
        assert apply_out["applied"] is True and apply_out["tableCount"] == 182, f"Unexpected tableCount: {apply_out}"

        op_out = json.loads(subprocess.run([str(BIN_DIR / "fsusblog-cli"), "operator", "lyuao"], env=env, check=True, capture_output=True, text=True).stdout)
        boot_out = json.loads(subprocess.run([str(BIN_DIR / "fsusblog-cli"), "admin-identity", "bootstrap", "lyuao"], env=env, check=True, capture_output=True, text=True).stdout)

        # Phase 3 setup: ECDSA P-256 signing key + appearance theme + checkpoint archive dir
        signing_key_path = tmpdir / "signing_key.pkcs8"
        tr_en_out = json.loads(subprocess.run(
            [str(BIN_DIR / "fsusblog-cli"), "publication-transparency", "enable", "key-v1", "--key-out", str(signing_key_path)],
            env=env, check=True, capture_output=True, text=True).stdout)
        assert tr_en_out["registeredInDb"] is True and signing_key_path.exists()

        appearance_dir = tmpdir / "appearance"
        appearance_dir.mkdir(parents=True, exist_ok=True)
        theme_css = b":root { --fsus-accent: #1a56db; }\nbody { font-feature-settings: 'cv02'; }\n"
        (appearance_dir / "minimal.css").write_bytes(theme_css)
        theme_digest = hashlib.sha256(theme_css).hexdigest()

        checkpoints_dir = tmpdir / "checkpoints"
        checkpoints_dir.mkdir(parents=True, exist_ok=True)

        http_port = free_tcp_port()
        # HTTP/2 (h2c prior knowledge) is natively integrated on the main server port.
        h2_port = http_port
        env.pop("FSUSBLOG_H2_LOOPBACK_PORT", None)
        env.pop("FSUSBLOG_H2_SHARED_LOOPBACK", None)
        origin = f"http://127.0.0.1:{http_port}"
        env["FSUSBLOG_PUBLIC_ORIGIN"] = origin
        env["FSUSBLOG_DATA_DIR"] = str(data_dir)
        env["FSUSBLOG_ARTICLE_READ_PROOF"] = "1"
        env["FSUSBLOG_SITE_TRAFFIC"] = "1"
        env["FSUSBLOG_SITE_TRAFFIC_COLLECT"] = "1"
        env["FSUSBLOG_SITE_PERSISTENT_REFRESH"] = "1"
        env["FSUSBLOG_READER_REGISTRATION"] = "1"
        env["FSUSBLOG_PASSKEY_RP_ID"] = "127.0.0.1"
        env["FSUSBLOG_SITE_PAGES"] = "1"
        env["FSUSBLOG_SIGNING_KEY_ID"] = "key-v1"
        env["FSUSBLOG_SIGNING_KEY_PATH"] = str(signing_key_path)
        env["FSUSBLOG_INTEGRITY_KEYS_JSON"] = tr_en_out["integrityKeysJson"]
        env["FSUSBLOG_APPEARANCE_ROOT"] = str(appearance_dir)
        env["FSUSBLOG_CHECKPOINT_ARCHIVE_PATH"] = str(checkpoints_dir)

        probe_vault_isolation = os.environ.get("FSUSBLOG_E2E_VAULT_ISOLATION") == "1"
        probe_background = probe_vault_isolation or os.environ.get("FSUSBLOG_E2E_BACKGROUND_REFRESH") == "1"
        background_vault_dir = tmpdir / "asynchronous-vault"
        if probe_background:
            background_vault_dir.mkdir()
            env["FSUSBLOG_VAULT_DIR"] = str(background_vault_dir.resolve())

        pause_export = os.environ.get("FSUSBLOG_E2E_PAUSE_EXPORT") == "1"
        if pause_export:
            # Exercise the existing renderer subprocess interface with a controlled, isolated fixture.
            tool_root = tmpdir.resolve() / "test-pdf-tool"
            (tool_root / "bin").mkdir(parents=True)
            (tool_root / "fonts").mkdir()
            (tool_root / "fonts" / "NotoSansCJKsc-Regular.otf").touch()
            renderer = tool_root / "render.c"
            renderer.write_text(r"""
#include <stdio.h>
#include <unistd.h>
int main(void) {
    char b[4096];
    while (read(STDIN_FILENO, b, sizeof b) > 0) {}
    FILE *mark = fopen("entered", "w");
    if (!mark) return 2;
    fclose(mark);
    for (int i = 0; i < 350; ++i) {
        if (access("resume", F_OK) == 0) {
            puts("FSUS-PDF-1");
            puts("controlled-export-test-output");
            return 0;
        }
        usleep(20000);
    }
    return 3;
}
""", encoding="utf-8")
            subprocess.run(["cc", str(renderer), "-o", str(tool_root / "bin" / "python3")], check=True)
            env["FSUSBLOG_DATA_DIR"] = str(data_dir.resolve())
            env["FSUSBLOG_PDF_TOOL_ROOT"] = str(tool_root)
            env["FSUSBLOG_PDF_TOOL_SHA256"] = "1" * 64

        probe_media_contention = os.environ.get("FSUSBLOG_E2E_MEDIA_POOL_CONTENTION") == "1"
        if probe_media_contention:
            env["FSUSBLOG_DB_POOL_SIZE"] = "1"

        for bad_var, bad_val in (("FSUSBLOG_ADAPTIVE_TRANSPORT", "maybe"), ("FSUSBLOG_H2_MAX_STREAMS", "999")):
            bad_res = subprocess.run(
                [str(BIN_DIR / "fsusblog-server"), "--host", "127.0.0.1", "--port", str(http_port)],
                env={**env, bad_var: bad_val},
                capture_output=True, text=True, timeout=5,
            )
            assert bad_res.returncode != 0 and bad_var in bad_res.stderr, f"Expected fail-closed for {bad_var}={bad_val}: {bad_res.stderr}"

        srv_proc = subprocess.Popen(
            [str(BIN_DIR / "fsusblog-server"), "--host", "127.0.0.1", "--port", str(http_port)],
            env=env,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )
        listen_line = srv_proc.stdout.readline()
        assert "Listening on" in listen_line and "adaptive=on" in listen_line, listen_line

        base_mut = {"Content-Type": "application/octet-stream", "Origin": origin, "Sec-Fetch-Site": "same-origin"}

        # 1. Fail-closed Security Gates:
        # 1a) Missing Sec-Fetch-Site / cross-site POST rejected with 403
        st, _, _, _ = http_req(
            http_port,
            "POST",
            "/api/v2/identity/sign-in.aeds",
            encode_aeds(32768, aeds_text(op_out["ticket"])),
            {"Content-Type": "application/octet-stream", "Origin": origin, "Sec-Fetch-Site": "cross-site"},
        )
        assert st == 403, f"Expected 403 on cross-site Sec-Fetch-Site, got {st}"

        # 1b) SignIn NEVER mints admin_session (V2 fail-closed 401 passkey_required!)
        st, _, _, _ = http_req(
            http_port,
            "POST",
            "/api/v2/identity/sign-in.aeds",
            encode_aeds(32768, aeds_text(op_out["ticket"])),
            base_mut,
        )
        assert st == 401, f"SignIn must fail closed with 401 passkey_required, got {st}"

        # 1c) Canonical Admin Origin Isolation (wrong Host -> 404 before auth)
        st, _, _, _ = http_req(
            http_port,
            "GET",
            "/api/v2/admin/identity/session.aeds",
            headers={"Host": "evil.example:80"},
        )
        assert st == 404, f"Wrong host on admin surface must return 404, got {st}"

        # 2. V2.1.0 Unified Administrator Passkey Provisioning & Login (ECDSA P-256 + CBOR + Ceremony Cookie)
        admin_jar: dict[str, str] = {}
        admin_key = SoftPasskey("127.0.0.1", origin)
        st, _, sc, raw = http_req(
            http_port,
            "POST",
            "/api/v2/identity/passkey/register/begin.aeds",
            encode_aeds(32768, aeds_text(boot_out["ticket"])),
            base_mut,
        )
        assert st == 200, f"PasskeyProvisionBegin failed: {st}"
        parse_cookie_jar(admin_jar, sc)
        state_tok, rp_id, admin_uh, chall = decode_passkey_register_begin(raw)
        assert rp_id == "127.0.0.1"

        reg_frame = admin_key.make_registration(state_tok, chall, admin_uh)
        st, _, sc, raw = http_req(
            http_port,
            "POST",
            "/api/v2/identity/passkey/register/complete.aeds",
            reg_frame,
            {**base_mut, "Cookie": cookie_header(admin_jar)},
        )
        assert st == 200 and decode_aeds(raw)[0] == 240, f"PasskeyProvisionComplete failed: {st}"
        parse_cookie_jar(admin_jar, sc)

        # Log in via unified Passkey login (mints unified fsus-v2-session cookie with admin authority)
        st, _, sc, raw = http_req(http_port, "POST", "/api/binary/auth/passkey/login/begin", b"", base_mut)
        assert st == 200, f"PasskeyLoginBegin failed: {st}"
        l_state, l_rp, l_chall = decode_passkey_login_begin(raw)
        assert l_rp == "127.0.0.1"
        assert_frame = admin_key.make_assertion(l_state, l_chall, discoverable=True)
        st, _, sc, raw = http_req(
            http_port,
            "POST",
            "/api/binary/auth/passkey/login/complete",
            assert_frame,
            base_mut,
        )
        assert st == 200 and decode_aeds(raw)[0] == 18, f"PasskeyLoginComplete failed: {st}"
        parse_cookie_jar(admin_jar, sc)

        # Verify AdminSession emits X-Fsus-Admin-Permission-Session & CSP includes wasm-unsafe-eval
        st, hdrs, _, raw = http_req(http_port, "GET", "/api/v2/admin/identity/session.aeds", headers={"Cookie": cookie_header(admin_jar)})
        assert st == 200 and decode_aeds(raw)[0] == 32830
        perm_sess = hdrs.get("x-fsus-admin-permission-session", "")
        assert len(perm_sess) == 64, f"Missing/invalid X-Fsus-Admin-Permission-Session: {perm_sess!r}"
        assert "'wasm-unsafe-eval'" in hdrs.get("content-security-policy", "")

        # 3. Unified Sign-Out + Second Passkey Login Assertion (with counter increment)
        st, _, sc, _ = http_req(http_port, "POST", "/api/v2/identity/sign-out.aeds", b"", {**base_mut, "Cookie": cookie_header(admin_jar)})
        assert st == 200
        parse_cookie_jar(admin_jar, sc)

        st, _, sc, raw = http_req(http_port, "POST", "/api/binary/auth/passkey/login/begin", b"", base_mut)
        assert st == 200
        l_state, l_rp, l_chall = decode_passkey_login_begin(raw)
        assert l_rp == "127.0.0.1"
        assert_frame = admin_key.make_assertion(l_state, l_chall, discoverable=True)
        st, _, sc, raw = http_req(
            http_port,
            "POST",
            "/api/binary/auth/passkey/login/complete",
            assert_frame,
            base_mut,
        )
        assert st == 200 and decode_aeds(raw)[0] == 18, f"Second PasskeyLoginComplete failed: {st}"
        parse_cookie_jar(admin_jar, sc)
        st, hdrs, _, _ = http_req(http_port, "GET", "/api/v2/admin/identity/session.aeds", headers={"Cookie": cookie_header(admin_jar)})
        assert st == 200
        perm_sess = hdrs["x-fsus-admin-permission-session"]
        auth_hdrs = {**base_mut, "Cookie": cookie_header(admin_jar), "X-Fsus-Admin-Permission-Session": perm_sess}

        # The HTTP/1.1 private media read remains permission-checked.
        st, hdr, _, raw = http_req(http_port, "GET", "/api/v2/media/list.aeds", headers=auth_hdrs)
        assert st == 200 and "no-store" in hdr.get("cache-control", ""), "Authenticated media list failed"
        assert decode_aeds(raw)[0] > 0, "Media list must remain AEDS"
        if probe_media_contention:
            verify_media_pool_contention(tmpdir, pg_port, pg_env, http_port, auth_hdrs, raw)
        st, _, _, _ = http_req(http_port, "GET", "/api/v2/media/list.aeds")
        assert st in (401, 403), "Anonymous media list must remain denied"

        # 4. Admin Handle Rename with Real Passkey Step-Up Bound to Command Fingerprint
        rename_cmd = encode_aeds(33079, aeds_text("lyuao") + aeds_text("lyuao_v3") + uuid.uuid4().bytes)
        # Without step-up proof -> 428
        st, _, _, _ = http_req(http_port, "POST", "/api/v2/admin/identity/handle/execute.aeds", rename_cmd, auth_hdrs)
        assert st == 428, f"AdminHandleExecute without step-up proof must return 428, got {st}"
        # Begin + Complete step-up
        st, _, _, raw = http_req(http_port, "POST", "/api/v2/admin/identity/handle/step-up/begin.aeds", rename_cmd, auth_hdrs)
        assert st == 200
        su_state, _, su_chall = decode_passkey_login_begin(raw)
        su_assert = admin_key.make_assertion(su_state, su_chall, discoverable=False)
        st, _, _, raw = http_req(http_port, "POST", "/api/v2/admin/identity/handle/step-up/complete.aeds", su_assert, auth_hdrs)
        assert st == 200
        su_proof = decode_mfa_challenge_result_proof(raw)
        st, _, _, raw = http_req(
            http_port, "POST", "/api/v2/admin/identity/handle/execute.aeds", rename_cmd, {**auth_hdrs, "X-Fsus-Mfa-Proof": su_proof}
        )
        assert st == 200 and decode_aeds(raw)[0] == 33080, f"AdminHandleExecute failed: {st}"

        # 5. Reader Self-Registration (PoW + Real WebAuthn Passkey) + Persistent Refresh Rotation + Replay Detection
        reader_jar: dict[str, str] = {}
        reader_key = SoftPasskey("127.0.0.1", origin)
        empty_ok = encode_aeds(240, struct.pack("<I", 1))
        st, _, _, _ = http_req(http_port, "GET", "/api/v2/identity/reader-registration/status.aeds")
        assert st == 200
        st, _, sc, raw = http_req(
            http_port, "POST", "/api/v2/identity/reader-registration/pow.aeds", empty_ok,
            {**base_mut, "X-Fsus-Pow-Client-Nonce": "0123456789abcdef0123456789abcdef"},
        )
        assert st == 200
        parse_cookie_jar(reader_jar, sc)
        pow_hdr = solve_pow_challenge(raw)
        st, _, sc, raw = http_req(
            http_port,
            "POST",
            "/api/v2/identity/reader-registration/begin.aeds",
            empty_ok,
            {**base_mut, "Cookie": cookie_header(reader_jar), "X-Fsus-Pow-Proof": pow_hdr},
        )
        assert st == 200, f"ReaderRegistrationBegin failed: {st}"
        r_state, _, r_uh, r_chall = decode_passkey_register_begin(raw)
        r_reg = reader_key.make_registration(r_state, r_chall, r_uh)
        st, _, sc, raw = http_req(
            http_port,
            "POST",
            "/api/v2/identity/reader-registration/complete.aeds",
            r_reg,
            {**base_mut, "Cookie": cookie_header(reader_jar)},
        )
        assert st == 200 and decode_aeds(raw)[0] == 240, f"ReaderRegistrationComplete failed: {st}"
        parse_cookie_jar(reader_jar, sc)

        # Reader Passkey Login with remember_me=True -> persistent refresh cookie + rotation!
        st, _, _, raw = http_req(http_port, "POST", "/api/binary/auth/passkey/login/begin", b"", base_mut)
        assert st == 200
        rl_state, _, rl_chall = decode_passkey_login_begin(raw)
        rl_assert = reader_key.make_assertion(rl_state, rl_chall, remember_me=True, discoverable=True)
        st, rhdrs, sc, raw = http_req(http_port, "POST", "/api/binary/auth/passkey/login/complete", rl_assert, base_mut)
        assert st == 200 and rhdrs.get("x-fsus-site-refresh") == "persistent"
        reader_jar.clear()
        parse_cookie_jar(reader_jar, sc)

        st, _, _, _ = http_req(http_port, "GET", "/api/v2/identity/refresh/status.aeds", headers={"Cookie": cookie_header(reader_jar)})
        assert st == 200
        st, _, sc, _ = http_req(http_port, "POST", "/api/v2/identity/refresh/rotate.aeds", b"", {**base_mut, "Cookie": cookie_header(reader_jar)})
        assert st == 200, f"SiteRefreshRotate failed: {st}"
        parse_cookie_jar(reader_jar, sc)

        # SitePasskeyManagement & AdminReaderAccounts
        st, _, _, raw = http_req(http_port, "GET", "/api/v2/identity/passkeys/manage.aeds", headers={"Cookie": cookie_header(reader_jar)})
        assert st == 200 and decode_aeds(raw)[0] == 33055
        st, _, _, raw = http_req(http_port, "GET", "/api/v2/admin/identity/readers.aeds", headers=auth_hdrs)
        assert st == 200 and decode_aeds(raw)[0] == 33072

        # 6. Subscription Enroll & Fail-Closed SubscriptionCancel (rejects missing/invalid proof)
        sub_frame = encode_aeds(32890, aeds_text("reader@example.com") + struct.pack("<i", 2))
        st, _, _, _ = http_req(http_port, "POST", "/api/v2/subscription/enroll.aeds", sub_frame, base_mut)
        assert st == 200
        st, _, _, _ = http_req(http_port, "POST", "/api/v2/subscription/cancel.aeds", sub_frame, base_mut)
        assert st in (400, 401), f"SubscriptionCancel without proof must fail closed, got {st}"
        st, _, _, _ = http_req(
            http_port, "POST", "/api/v2/subscription/cancel.aeds", sub_frame, {**base_mut, "X-Fsus-Subscription-Proof": "0" * 64}
        )
        assert st == 200, f"SubscriptionCancel anti-enumeration response expected 200, got {st}"
        still_en = subprocess.run(
            [str(PG_BIN / "psql"), "-h", str(tmpdir), "-p", str(pg_port), "-U", "fsus_app", "-d", "fsusblog_v3", "-tAc", "SELECT COUNT(*) FROM public.site_subscription WHERE enabled"],
            env={**pg_env, "PGPASSWORD": "Scram#V3!Secret99"},
            check=True,
            capture_output=True,
            text=True,
        ).stdout.strip()
        assert still_en == "1", f"Forged proof must NOT cancel active subscription (got enabled count={still_en})"

        # 7. Create Category + 3 Tags (exercises coalesced snapshot rebuild + binary PG decode)
        cat_pay = struct.pack("<iq", 0, 0) + uuid.uuid4().bytes + aeds_text("系统内核") + aeds_text("底层性能优化")
        st, _, _, raw = http_req(http_port, "POST", "/api/v2/admin/identity/taxonomy/categories/create.aeds", encode_aeds(33058, cat_pay), auth_hdrs)
        assert st == 200 and decode_aeds(raw)[0] == 33059
        cat_id = struct.unpack_from("<i", decode_aeds(raw)[1], 0)[0]

        tag_ids = []
        for tname in ("C++23", "WAND", "PostgreSQL18"):
            tag_pay = struct.pack("<iq", 0, 0) + uuid.uuid4().bytes + aeds_text(tname) + aeds_text("desc")
            st, _, _, raw = http_req(http_port, "POST", "/api/v2/admin/identity/taxonomy/tags/create.aeds", encode_aeds(33060, tag_pay), auth_hdrs)
            assert st == 200 and decode_aeds(raw)[0] == 32945
            tag_ids.append(struct.unpack_from("<i", decode_aeds(raw)[1], 0)[0])

        # 8. Save Draft + Batch unnest() TaxonomyAssignment + Publish Article #1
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

        authored_summary = "An explicit snapshot summary, not part of the article body."
        summary_pay = struct.pack("<iq", art_id, cur_rev) + uuid.uuid4().bytes + aeds_text(authored_summary)
        st, _, _, raw = http_req(http_port, "POST", "/api/v2/authoring/summary.aeds", encode_aeds(33016, summary_pay), auth_hdrs)
        assert st == 200
        cur_rev = struct.unpack_from("<iq", decode_aeds(raw)[1], 0)[1]

        pub_pay = struct.pack("<iq", art_id, cur_rev) + uuid.uuid4().bytes + aeds_text(art_title) + aeds_text(art_body)
        st, _, _, raw = http_req(http_port, "POST", "/api/v2/authoring/publish.aeds", encode_aeds(32771, pub_pay), auth_hdrs)
        assert st == 200

        # 9. Feeds / Sitemap / Robots / V2 HTML routes + ArticleDetail Gzip
        for p in ("/feed/rss.xml", "/feed/atom.xml", "/feed/feed.json", "/sitemap.xml", "/robots.txt", "/about", "/admin"):
            st, _, _, body = http_req(http_port, "GET", p)
            assert st == 200 and len(body) > 0, f"Public/Feed route {p} failed: {st}"
            if p == "/feed/rss.xml":
                rss = ET.fromstring(body)
            elif p == "/feed/atom.xml":
                atom = ET.fromstring(body)
            elif p == "/sitemap.xml":
                sitemap = ET.fromstring(body)

        atom_ns = {"a": "http://www.w3.org/2005/Atom"}
        article_path = f"/article/{art_id}"
        rss_item = next(item for item in rss.findall("./channel/item") if item.findtext("link", "").endswith(article_path))
        atom_entry = next(
            entry for entry in atom.findall("a:entry", atom_ns)
            if entry.findtext("a:id", "", atom_ns).endswith(article_path)
        )

        def rss_time(iso: str) -> str:
            assert iso.endswith("Z"), iso
            stamp = datetime.datetime.fromisoformat(iso[:-1] + "+00:00")
            return email.utils.format_datetime(stamp.replace(microsecond=0))

        assert rss_item.findtext("pubDate") == rss_time(atom_entry.findtext("a:published", "", atom_ns))
        assert rss.findtext("channel/lastBuildDate") == rss_time(atom.findtext("a:updated", "", atom_ns))

        sm_ns = {"s": "http://www.sitemaps.org/schemas/sitemap/0.9"}
        sm_article = next(
            url for url in sitemap.findall("s:url", sm_ns)
            if url.findtext("s:loc", "", sm_ns).endswith(article_path)
        )
        assert sm_article.findtext("s:lastmod", "", sm_ns) == max(
            atom_entry.findtext("a:published", "", atom_ns), atom_entry.findtext("a:updated", "", atom_ns)
        )[:10]

        st, _, _, raw_det = http_req(http_port, "GET", f"/api/binary/article/{art_id}.aeds")
        assert st == 200 and decode_aeds(raw_det)[0] == 2
        st, gz_hdrs, _, gz_det = http_req(http_port, "GET", f"/api/binary/article/{art_id}.aeds", headers={"Accept-Encoding": "gzip"})
        assert st == 200 and gz_hdrs.get("content-encoding") == "gzip" and "accept-encoding" in gz_hdrs.get("vary", "").lower()
        assert gzip.decompress(gz_det) == raw_det

        # 9b. Integrated HTTP/2 (h2c) verification on the shared production port
        before = b"PRI * HTTP/"
        with socket.create_connection(("127.0.0.1", h2_port), timeout=2) as peer:
            peer.sendall(before)
            peer.settimeout(.1)
            try:
                early = peer.recv(1)
            except socket.timeout:
                pass
            else:
                raise AssertionError(f"partial HTTP/2 preface produced output: {early!r}")
            peer.settimeout(2)
            peer.sendall(b"2.0\r\n\r\nSM\r\n\r\n" + b"\x00\x00\x00\x04\x00\x00\x00\x00\x00")
            frame = b""
            while len(frame) < 9:
                part = peer.recv(9 - len(frame))
                assert part, "shared listener closed before server SETTINGS"
                frame += part
            assert frame[3:] == b"\x04\x00\x00\x00\x00\x00", frame
        print("Integrated HTTP/2 port recognized a fragmented HTTP/2 preface.")

        output = tmpdir / "h2-body.bin"
        for path in ("/feed/rss.xml", f"/api/binary/article/{art_id}.aeds"):
            st, _, _, expected = http_req(http_port, "GET", path)
            result = subprocess.run(
                ["curl", "--http2-prior-knowledge", "--fail", "--silent", "--show-error",
                 "--noproxy", "*", "--max-time", "5", "--output", str(output),
                 "--write-out", "%{http_version}", f"http://127.0.0.1:{h2_port}{path}"],
                capture_output=True, text=True, check=True, timeout=7,
            )
            assert st == 200 and result.stdout == "2" and output.read_bytes() == expected, path

        # Verify gzip negotiation & multiplexed parallel streams on 1 HTTP/2 TCP connection
        gz_out = tmpdir / "h2-gz.bin"
        result = subprocess.run(
            ["curl", "--http2-prior-knowledge", "--fail", "--silent", "--show-error",
             "--noproxy", "*", "--max-time", "5", "-H", "Accept-Encoding: gzip",
             "--output", str(gz_out), "--write-out", "%{http_version}",
             f"http://127.0.0.1:{h2_port}/api/binary/article/{art_id}.aeds"],
            capture_output=True, text=True, check=True, timeout=7,
        )
        assert result.stdout == "2" and gzip.decompress(gz_out.read_bytes()) == raw_det, "HTTP/2 gzip mismatch"

        par_cmd = [
            "curl", "--http2-prior-knowledge", "--fail", "--silent", "--show-error",
            "--noproxy", "*", "--max-time", "5", "--parallel", "--parallel-max", "8",
            "--write-out", "%{http_version} %{http_code} %{num_connects}\n",
        ]
        for path in ("/feed/rss.xml", "/feed/atom.xml", "/sitemap.xml", f"/api/binary/article/{art_id}.aeds") * 2:
            par_cmd += ["--url", f"http://127.0.0.1:{h2_port}{path}", "--output", "/dev/null"]
        par_res = subprocess.run(par_cmd, capture_output=True, text=True, check=True, timeout=10)
        par_rows = [line.split() for line in par_res.stdout.splitlines()]
        assert len(par_rows) == 8 and all(r[0] == "2" and r[1] == "200" for r in par_rows), par_rows
        assert sum(int(r[2]) for r in par_rows) == 1, f"Expected 1 multiplexed HTTP/2 connection, got {par_rows}"
        print("Integrated HTTP/2 RSS, AEDS, gzip, and 8-stream multiplexed requests verified.")

        if os.environ.get("FSUSBLOG_E2E_H2_BENCH") == "1":
            subprocess.run(
                [sys.executable, str(REPO / "tools" / "bench_http_protocols.py"),
                 f"http://127.0.0.1:{http_port}", f"http://127.0.0.1:{h2_port}",
                 f"/api/binary/article/{art_id}.aeds"],
                check=True,
            )


        # 10. Search Corpus LSM Incremental Rebuild + Pre-encoded Projections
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
        rev2 = struct.unpack_from("<iq", decode_aeds(raw)[1], 0)[1]

        st, corp2_hdrs, _, _ = http_req(http_port, "GET", "/api/v2/public/search-corpus")
        assert st == 200 and corp2_hdrs["etag"] != etag1
        st, _, _, _ = http_req(http_port, "GET", "/api/v2/public/search-corpus", headers={"If-None-Match": corp2_hdrs["etag"]})
        assert st == 304

        # Two warm refreshes must retain an unchanged authored summary as well
        # as a derived summary. An edited draft must not replace published text.
        def assert_snapshot_text():
            for article_id, title, expected_summary in (
                (art_id, art_title, authored_summary),
                (art2_id, art2_title, "通过 64-doc"),
            ):
                st, _, _, detail = http_req(http_port, "GET", f"/api/binary/article/{article_id}.aeds")
                assert st == 200
                frame_type, payload = decode_aeds(detail)
                assert frame_type == 2
                record = struct.unpack_from("<I", payload, 12)[0]
                blob = struct.unpack_from("<I", payload, 36)[0]
                title_start, title_len = struct.unpack_from("<II", payload, record + 76)
                summary_start, summary_len = struct.unpack_from("<II", payload, record + 92)
                assert payload[blob + title_start:blob + title_start + title_len].decode("utf-8") == title
                summary = payload[blob + summary_start:blob + summary_start + summary_len].decode("utf-8")
                if article_id == art_id:
                    assert summary == expected_summary
                else:
                    assert expected_summary in summary

        assert_snapshot_text()
        draft_title = "Unpublished title must stay private"
        edited = struct.pack("<iq", art2_id, rev2) + uuid.uuid4().bytes + aeds_text(draft_title) + aeds_text(art2_body)
        st, _, _, _ = http_req(http_port, "POST", "/api/v2/authoring/save.aeds", encode_aeds(32771, edited), auth_hdrs)
        assert st == 200
        refresh_tag = struct.pack("<iq", 0, 0) + uuid.uuid4().bytes + aeds_text("Warm snapshot refresh") + aeds_text("")
        st, _, _, _ = http_req(http_port, "POST", "/api/v2/admin/identity/taxonomy/tags/create.aeds", encode_aeds(33060, refresh_tag), auth_hdrs)
        assert st == 200
        assert_snapshot_text()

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

        # 11. Bounded CommentRoots Read, Visibility and Cursor Parity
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
          ({art_id}, 204, 101, 101, 0, 101, 1, 1, false, 'Reply 4', 3, 'Replier', 'zh-CN', pg_catalog.clock_timestamp()),
          ({art_id}, 200, 101, 101, 0, 101, 1, 1, false, 'Blocked reply', 3, 'Replier', 'zh-CN', pg_catalog.clock_timestamp());
        UPDATE public.comment SET deleted = true WHERE article_id={art_id} AND id=102;
        INSERT INTO public.comment_blocked_region (article_id, comment_id, region_code)
          VALUES ({art_id}, 103, 'ZZ'), ({art_id}, 200, 'ZZ');
        INSERT INTO public.comment
          (article_id, id, root_id, depth, moderation_status, deleted, body, author_mode, display_name, display_language, created_at)
          SELECT {art2_id}, i, i, 0, 1, false, 'Cursor root ' || i || '.', 3, 'Fixture', 'en', clock_timestamp()
          FROM generate_series(300, 321) i;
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
        assert ctype == 208 and b"Root comment 1" in cpay and b"Reply 1" in cpay and b"Reply 3" in cpay and b"Reply 4" not in cpay
        assert struct.unpack_from("<q?i", cpay) == (0, False, 2)
        assert all(hidden not in cpay for hidden in (b"Root comment 2", b"Root comment 3", b"Blocked reply"))
        root2 = struct.calcsize("<q?i")
        assert struct.unpack_from("<q", cpay, root2)[0] == 102 and cpay[root2 + 40] == 1
        root1 = root2 + 64 + struct.unpack_from("<i", cpay, root2 + 60)[0] + 4  # Deleted root + empty children count.
        assert struct.unpack_from("<q", cpay, root1)[0] == 101
        assert struct.unpack_from("<i", cpay, root1 + 36)[0] == 3 and cpay[root1 + 41] == 1

        for query, expected, visible, hidden in (
            ("", (302, True, 20), b"Cursor root 302.", b"Cursor root 301."),
            ("?cursor=302", (0, False, 2), b"Cursor root 301.", b"Cursor root 302."),
            ("?cursor=-1", (0, False, 0), None, b"Cursor root "),
        ):
            st, _, _, raw = http_req(http_port, "GET", f"/api/binary/comment/{art2_id}{query}")
            ctype, cpay = decode_aeds(raw)
            assert st == 200 and ctype == 208 and struct.unpack_from("<q?i", cpay) == expected
            assert hidden not in cpay and (visible is None or visible in cpay)


        # Public context, child lists and thread pagination use the same live visibility rules.
        for target, article, expected, included, excluded in (
            (202, art_id, (202, 101, 1, 2, False, True, False, True),
             (b"Reply 1", b"Reply 2", b"Reply 3"), (b"Reply 4", b"Blocked reply")),
            (302, art2_id, (302, 302, 0, 2, False, True, True, True),
             (b"Cursor root 301.", b"Cursor root 302.", b"Cursor root 303."), (b"Cursor root 300.", b"Cursor root 304.")),
            (200, art_id, (0, 0, 0, 0, True, False, False, False), (), (b"Blocked reply",)),
            (102, art_id, (0, 0, 0, 0, True, False, False, False), (), (b"Root comment 2",)),
        ):
            st, _, _, raw = http_req(http_port, "GET", f"/api/binary/comment/{article}/context/{target}?window=2")
            ctype, body = decode_aeds(raw)
            assert st == 200 and ctype == 210 and struct.unpack_from("<qqii????", body) == expected
            assert all(item in body for item in included) and all(item not in body for item in excluded)
        for parent, count in ((101, 4), (201, 0)):
            st, _, _, raw = http_req(http_port, "GET", f"/api/binary/comment/{art_id}/children/{parent}")
            ctype, body = decode_aeds(raw)
            assert st == 200 and ctype == 209 and struct.unpack_from("<qqqii", body) == (parent, 101, 0, count, 0)
            assert b"Blocked reply" not in body
        st, _, _, _ = http_req(http_port, "GET", f"/api/binary/comment/{art_id}/children/999999")
        assert st == 404
        st, _, _, raw = http_req(http_port, "GET", f"/api/binary/comment/{art_id}/thread/101?cursor=202")
        ctype, body = decode_aeds(raw)
        assert st == 200 and ctype == 8 and struct.unpack_from("<qq?i", body) == (101, 0, False, 2)
        assert b"Reply 3" in body and b"Reply 4" in body and b"Reply 2" not in body

        # 12. Private Media Upload + ArticleMedia Attach/Detach + EnsureUnreferenced 409 + Phase 2 E2E
        png_bytes = make_tiny_png()
        st, _, _, raw = http_req(
            http_port,
            "POST",
            "/api/v2/media/upload.aeds?name=cover.png",
            png_bytes,
            {"Content-Type": "image/png", "Origin": origin, "Sec-Fetch-Site": "same-origin", "Cookie": cookie_header(admin_jar), "X-Fsus-Client-Mutation-Id": str(uuid.uuid4())},
        )
        assert st == 200 and decode_aeds(raw)[0] == 32795
        m_pay = decode_aeds(raw)[1]
        # PrivateMediaItems: i32 version, bool hasMore, i32 count, uuid id
        media_uuid_bytes = m_pay[9:25]
        media_uuid = uuid.UUID(bytes=media_uuid_bytes)

        st, hdr, _, listed = http_req(http_port, "GET", "/api/v2/media/list.aeds", headers=auth_hdrs)
        assert st == 200 and "no-store" in hdr.get("cache-control", "") and listed == raw, (
            "Scheduled media list must match the synchronous single-item response byte-for-byte")

        # Verify deferred_work scheduled SQL media list + sendfile_fd private media read over HTTP/2!
        h2_auth_args = [arg for item in auth_hdrs.items() for arg in ("-H", f"{item[0]}: {item[1]}")]
        h2_media_out = tmpdir / "h2-media-list.bin"
        res = subprocess.run(
            ["curl", "--http2-prior-knowledge", "--fail", "--silent", "--show-error", "--noproxy", "*",
             "--max-time", "5", "--output", str(h2_media_out), "--write-out", "%{http_version}",
             *h2_auth_args, f"http://127.0.0.1:{h2_port}/api/v2/media/list.aeds"],
            capture_output=True, text=True, check=True, timeout=7,
        )
        assert res.stdout == "2" and h2_media_out.read_bytes() == listed, (
            "HTTP/2 scheduled media list must match HTTP/1.1 byte-for-byte")

        st_raw, _, _, h1_media_raw = http_req(http_port, "GET", f"/api/v2/media/raw/{media_uuid}", headers=auth_hdrs)
        assert st_raw == 200 and len(h1_media_raw) > 0, f"HTTP/1.1 private media raw failed: {st_raw}"
        h2_raw_out = tmpdir / "h2-media-raw.bin"
        res = subprocess.run(
            ["curl", "--http2-prior-knowledge", "--fail", "--silent", "--show-error", "--noproxy", "*",
             "--max-time", "5", "--output", str(h2_raw_out), "--write-out", "%{http_version}",
             *h2_auth_args, f"http://127.0.0.1:{h2_port}/api/v2/media/raw/{media_uuid}"],
            capture_output=True, text=True, check=True, timeout=7,
        )
        assert res.stdout == "2" and h2_raw_out.read_bytes() == h1_media_raw, (
            "HTTP/2 sendfile_fd private media raw must match HTTP/1.1 byte-for-byte")

        before = struct.unpack_from("<q", m_pay, 41)[0]
        st, _, _, older = http_req(
            http_port, "GET", f"/api/v2/media/list.aeds?before={before}&beforeId={media_uuid}", headers=auth_hdrs)
        assert st == 200 and struct.unpack_from("<i", decode_aeds(older)[1], 5)[0] == 0, (
            "Scheduled media list must preserve cursor binding")

        # Attach media to Article #1 -> EnsureUnreferenced blocks PrivateMediaRemove with 409!
        att_pay = struct.pack("<iq", art_id, cur_rev + 1) + uuid.uuid4().bytes + media_uuid_bytes + b"\x01"
        st, _, _, raw = http_req(http_port, "POST", "/api/v2/authoring/draft/media.aeds", encode_aeds(32871, att_pay), auth_hdrs)
        assert st == 200 and decode_aeds(raw)[0] == 32770
        st, _, _, _ = http_req(http_port, "POST", f"/api/v2/media/{media_uuid}/remove.aeds", b"", auth_hdrs)
        assert st == 409, f"Referenced private media must return 409 on remove, got {st}"

        # Canvas Create + List + Portable .fsuscanvas Bundle Export
        canvas_uuid = uuid.uuid4()
        edge_uuid = uuid.uuid4()
        c_create = encode_aeds(32773, canvas_uuid.bytes + edge_uuid.bytes + struct.pack("<ii", art_id, art2_id))
        st, _, _, raw = http_req(http_port, "POST", "/api/v2/authoring/canvas/create.aeds", c_create, auth_hdrs)
        assert st == 200 and decode_aeds(raw)[0] == 32774
        st, _, _, raw = http_req(http_port, "GET", "/api/v2/authoring/canvas/documents.aeds", headers=auth_hdrs)
        assert st == 200 and decode_aeds(raw)[0] == 32812
        st, bundle_hdrs, _, bundle_raw = http_req(http_port, "GET", f"/api/v2/authoring/canvas/documents/{canvas_uuid}/bundle", headers=auth_hdrs)
        assert st == 200 and "application/vnd.fsus.canvas+json" in bundle_hdrs.get("content-type", "") and "nodes" in json.loads(bundle_raw), f"Canvas bundle export must return .fsuscanvas JSON, got {st}"

        # Workspace Layout + Recent Opens + Author Full-Text Search
        lay_pay = struct.pack("<iqii", 1, 0, art_id, 1) + struct.pack("<i", art_id) + b"\x01"
        st, _, _, raw = http_req(http_port, "POST", "/api/v2/authoring/workspace/layout.aeds", encode_aeds(32914, lay_pay), auth_hdrs)
        assert st == 200 and decode_aeds(raw)[0] == 32913
        ro_pay = struct.pack("<iq", 1, 0) + uuid.uuid4().bytes + struct.pack("<iq", art_id, cur_rev + 2)
        st, _, _, raw = http_req(http_port, "POST", "/api/v2/authoring/recent-opens.aeds", encode_aeds(32959, ro_pay), auth_hdrs)
        assert st == 200 and decode_aeds(raw)[0] == 32960
        st, _, _, raw = http_req(http_port, "POST", "/api/v2/authoring/full-text/search.aeds", encode_aeds(33006, aeds_text("引擎")), auth_hdrs)
        assert st == 200

        # DOCX and EPUB must keep the original stored media bytes, not just a valid ZIP header.
        expected_image = (data_dir / "private-media" / str(media_uuid)).read_bytes()
        for fmt, image_prefix in ((3, "word/media/image1."), (4, "OEBPS/images/img1.")):
            exp_tid = uuid.uuid4()
            exp_create = encode_aeds(33044, exp_tid.bytes + struct.pack("<iqqB", art_id, cur_rev + 2, cur_rev + 2, fmt))
            st, _, _, _ = http_req(http_port, "POST", "/api/v2/authoring/document-exports/create.aeds", exp_create, auth_hdrs)
            assert st == 200
            for _ in range(25):
                st, _, _, dl_bytes = http_req(
                    http_port, "POST", "/api/v2/authoring/document-exports/download.aeds",
                    encode_aeds(33045, exp_tid.bytes), auth_hdrs,
                )
                if st == 200:
                    break
                time.sleep(0.25)
            assert st == 200, f"Async document export (format={fmt}) failed: status={st}"
            with zipfile.ZipFile(io.BytesIO(dl_bytes)) as archive:
                assert archive.testzip() is None
                images = [entry for entry in archive.infolist() if entry.filename.startswith(image_prefix)]
                assert len(images) == 1 and images[0].compress_type == zipfile.ZIP_STORED
                assert archive.read(images[0]) == expected_image

        # Seed a durable claim left by a previous process and a queued task past its deadline.
        # No shared application state or external renderer is involved.
        abandoned_id, expired_id = uuid.uuid4(), uuid.uuid4()
        def export_sql(sql: str) -> str:
            return subprocess.run(
                [str(PG_BIN / "psql"), "-h", str(tmpdir), "-p", str(pg_port), "-U", "fsus_app",
                 "-d", "fsusblog_v3", "-v", "ON_ERROR_STOP=1", "-tAc", sql],
                env=pg_env, check=True, capture_output=True, text=True,
            ).stdout.strip()

        if os.environ.get("FSUSBLOG_E2E_AUTHOR_TEXT_BATCH") == "1":
            tokens = [f"BatchWord{i:03d}" for i in range(150)]
            batch_body = "## Batch Heading\n\n汉😀 " + " ".join(tokens)
            batch_draft = struct.pack("<iq", 0, 0) + uuid.uuid4().bytes + aeds_text("Posting batch fixture") + aeds_text(batch_body)
            st, _, _, raw = http_req(http_port, "POST", "/api/v2/authoring/save.aeds", encode_aeds(32771, batch_draft), auth_hdrs)
            assert st == 200
            batch_id, batch_rev = struct.unpack_from("<iq", decode_aeds(raw)[1])
            deadline = time.monotonic() + 20
            while time.monotonic() < deadline:
                if export_sql(f"SELECT revision FROM public.author_text_document WHERE article_id={batch_id}") == str(batch_rev):
                    break
                time.sleep(0.2)
            else:
                raise AssertionError("Background author-text worker did not commit the posting batch")
            rows = export_sql(
                "SELECT ordinal, convert_from(term,'UTF8'), start_u16, end_u16, start_u8, end_u8 "
                f"FROM public.author_text_posting WHERE article_id={batch_id} AND field=2 ORDER BY ordinal"
            ).splitlines()
            expected_rows = []
            for ordinal, term in enumerate(["Batch", "Heading", "汉", *tokens]):
                start = batch_body.index(term)
                end = start + len(term)
                expected_rows.append("|".join(map(str, (
                    ordinal, term.lower(), len(batch_body[:start].encode("utf-16-le")) // 2,
                    len(batch_body[:end].encode("utf-16-le")) // 2,
                    len(batch_body[:start].encode("utf-8")), len(batch_body[:end].encode("utf-8")),
                ))))
            assert rows == expected_rows, "Posting rows across batch boundaries differ in terms, order or offsets"
            headings = export_sql(
                "SELECT ordinal, convert_from(term,'UTF8'), segment FROM public.author_text_posting "
                f"WHERE article_id={batch_id} AND field=4 ORDER BY ordinal"
            ).splitlines()
            assert headings == ["0|batch|1", "1|heading|1"]
            print("[author-text-batch] background worker committed 153 body postings and heading segments with exact offsets")

        if os.environ.get("FSUSBLOG_E2E_PROPERTY_TEXT_BATCH") == "1":
            draft = struct.pack("<iq", 0, 0) + uuid.uuid4().bytes + aeds_text("Property batch fixture") + aeds_text("Fixture")
            st, _, _, raw = http_req(http_port, "POST", "/api/v2/authoring/save.aeds", encode_aeds(32771, draft), auth_hdrs)
            assert st == 200
            property_article_id = struct.unpack_from("<i", decode_aeds(raw)[1])[0]
            definition = uuid.uuid4()
            owner = uuid.UUID(export_sql(f"SELECT owner_id FROM public.article WHERE id={property_article_id}"))
            big_terms = ["汉", *(f"PropTok{i:03d}" for i in range(150))]
            first_value = "汉😀 " + " ".join(big_terms[1:])
            export_sql(
                "BEGIN; "
                f"INSERT INTO public.property_schema VALUES ('{owner}',1) ON CONFLICT DO NOTHING; "
                f"INSERT INTO public.property_definition VALUES ('{owner}','{definition}','batch_fixture',1,repeat('0',64),'{{}}'); "
                f"INSERT INTO public.property_article VALUES ({property_article_id},'{owner}',1) ON CONFLICT DO NOTHING; "
                f"INSERT INTO public.property_value VALUES ({property_article_id},'{owner}','{definition}',"
                f"to_jsonb('{first_value}'::text),'{{}}'::integer[]); "
                "COMMIT;"
            )

            def verify_property_batch(terms):
                expected_revision = int(export_sql(f"SELECT revision FROM public.property_article WHERE article_id={property_article_id}"))
                doc = f"article_id={property_article_id} AND definition_id='{definition}'"
                raw_value = export_sql(f"SELECT data::text FROM public.property_value WHERE {doc}")
                export_sql(
                    "INSERT INTO public.author_text_rebuild_job "
                    "(owner_id,profile,definition_id,owner_generation,schema_revision,definition_revision,available_at) "
                    f"SELECT id,4,'{definition}',generation,1,1,clock_timestamp() FROM public.blog_user WHERE id='{owner}'"
                )
                expected_digest = hashlib.sha256(raw_value.encode()).hexdigest()
                deadline = time.monotonic() + 20
                while time.monotonic() < deadline:
                    result = export_sql(
                        "SELECT definition_revision,value_revision,encode(source_digest,'hex') "
                        f"FROM public.author_text_property_document WHERE {doc}"
                    )
                    if result == f"1|{expected_revision}|{expected_digest}":
                        break
                    time.sleep(0.2)
                else:
                    raise AssertionError("Background worker did not commit the expected property revision and digest")
                rows = export_sql(
                    "SELECT ordinal, convert_from(term,'UTF8'), start_u16, end_u16, start_u8, end_u8 "
                    f"FROM public.author_text_property_posting WHERE {doc} ORDER BY ordinal"
                ).splitlines()
                expected = []
                for ordinal, term in enumerate(terms):
                    start = raw_value.index(term)
                    end = start + len(term)
                    expected.append("|".join(map(str, (
                        ordinal, term.lower(), len(raw_value[:start].encode("utf-16-le")) // 2,
                        len(raw_value[:end].encode("utf-16-le")) // 2,
                        len(raw_value[:start].encode("utf-8")), len(raw_value[:end].encode("utf-8")),
                    ))))
                assert rows == expected, "Property posting order, term bytes, offsets or replacement differ"

            verify_property_batch(big_terms)
            export_sql(
                "BEGIN; "
                f"UPDATE public.property_value SET data=to_jsonb('CleanOnly'::text) WHERE article_id={property_article_id} AND definition_id='{definition}'; "
                f"UPDATE public.property_article SET revision=revision+1 WHERE article_id={property_article_id}; COMMIT;"
            )
            verify_property_batch(["CleanOnly"])
            print("[property-text-batch] checked 151 exact postings, digest and revision; rebuild removed all obsolete terms")

        for task_id, state, created_age, expires_in in (
            (abandoned_id, 2, "2 minutes", "10 minutes"),
            (expired_id, 1, "4 minutes", "-2 minutes"),
        ):
            start_sql = "clock_timestamp() - interval '1 minute'" if state == 2 else "NULL"
            inserted = export_sql(
                "INSERT INTO public.author_document_export "
                "(owner_id,id,article_id,expected_revision,source_revision,author_generation,format,state,created_at,started_at,expires_at,source_digest) "
                f"SELECT owner_id,'{task_id}',article_id,expected_revision,source_revision,author_generation,1,{state},"
                f"clock_timestamp() - interval '{created_age}',"
                f"{start_sql},"
                f"clock_timestamp() + interval '{expires_in}',source_digest "
                f"FROM public.author_document_export WHERE id = '{exp_tid}' RETURNING id"
            )
            assert str(task_id) in inserted, "Document export recovery fixture must be inserted"

        for _ in range(25):
            st, _, _, exported = http_req(
                http_port, "POST", "/api/v2/authoring/document-exports/download.aeds",
                encode_aeds(33045, abandoned_id.bytes), auth_hdrs,
            )
            if st == 200:
                break
            time.sleep(0.25)
        assert st == 200 and art_title.encode() in exported, "An abandoned running export must be reclaimed and rendered"
        for _ in range(25):
            if export_sql(f"SELECT count(*) FROM public.author_document_export WHERE id = '{expired_id}'") == "0":
                break
            time.sleep(0.25)
        else:
            raise AssertionError("Expired export must be pruned, not rendered")

        if pause_export:
            pause_tid = uuid.uuid4()
            payload = encode_aeds(33044, pause_tid.bytes + struct.pack("<iqqB", art_id, cur_rev + 2, 1, 2))
            st, _, _, _ = http_req(http_port, "POST", "/api/v2/authoring/document-exports/create.aeds", payload, auth_hdrs)
            assert st == 200, f"Controlled PDF export creation failed: {st}"
            for _ in range(150):
                entered = next(data_dir.glob("pdf_scratch_*/entered"), None)
                if entered is not None:
                    break
                time.sleep(0.04)
            assert entered is not None, "Configured renderer did not enter the pause fixture"
            try:
                assert export_sql(f"SELECT state FROM public.author_document_export WHERE id = '{pause_tid}'") == "2"
                expired_proof = secrets.token_hex(32)
                export_sql(
                    "INSERT INTO public.scoped_pow_consumed VALUES "
                    f"(decode('{expired_proof}', 'hex'), clock_timestamp() - interval '1 minute')"
                )
                for _ in range(80):
                    if export_sql(
                        f"SELECT count(*) FROM public.scoped_pow_consumed WHERE digest=decode('{expired_proof}', 'hex')"
                    ) == "0":
                        break
                    time.sleep(0.04)
                else:
                    raise AssertionError("Maintenance must run while export rendering is paused")
                assert not (entered.parent / "resume").exists()
                request = encode_aeds(33045, pause_tid.bytes)
                st, _, _, cancelled = http_req(
                    http_port, "POST", "/api/v2/authoring/document-exports/cancel.aeds", request, auth_hdrs,
                )
                assert st == 200 and decode_aeds(cancelled)[1][37] == 5, "Running export must cancel while renderer is paused"
            finally:
                (entered.parent / "resume").touch()
            # Queue another job and wait for it: this forces the prior render attempt to finish before checking its state.
            follow_tid = uuid.uuid4()
            payload = encode_aeds(33044, follow_tid.bytes + struct.pack("<iqqB", art_id, cur_rev + 2, 1, 1))
            st, _, _, _ = http_req(http_port, "POST", "/api/v2/authoring/document-exports/create.aeds", payload, auth_hdrs)
            assert st == 200
            for _ in range(25):
                if export_sql(f"SELECT state FROM public.author_document_export WHERE id = '{follow_tid}'") == "3":
                    break
                time.sleep(0.25)
            else:
                raise AssertionError("Following export did not finish after releasing the renderer")
            assert export_sql(
                f"SELECT state, output IS NULL FROM public.author_document_export WHERE id = '{pause_tid}'"
            ) == "5|t", "Late PDF output must not overwrite cancellation"
            print("Paused PDF maintenance progress, cancellation and stale output rejection passed.")

        # Admin Governance: Inventory, Taxonomy List & Dependency Query & Delete Guard (409), SiteTraffic, AdminInboxQueue
        st, _, _, raw = http_req(http_port, "GET", "/api/v2/admin/identity/articles.aeds", headers=auth_hdrs)
        assert st == 200 and decode_aeds(raw)[0] == 32840
        st, _, _, raw = http_req(http_port, "GET", "/api/v2/admin/identity/taxonomy/categories.aeds", headers=auth_hdrs)
        assert st == 200 and decode_aeds(raw)[0] == 32864
        st, _, _, raw = http_req(http_port, "GET", f"/api/v2/admin/identity/taxonomy/categories.aeds?dependency={cat_id}", headers=auth_hdrs)
        assert st == 200 and decode_aeds(raw)[0] == 33070
        st, _, _, raw = http_req(http_port, "POST", f"/api/v2/admin/identity/taxonomy/categories/{cat_id}/delete.aeds", b"", auth_hdrs)
        assert st == 409 and decode_aeds(raw)[0] == 251, f"Deleting referenced category must return 409 ApiError, got {st}"
        st, _, _, raw = http_req(http_port, "GET", "/api/v2/admin/identity/site-traffic.aeds", headers=auth_hdrs)
        assert st == 200 and decode_aeds(raw)[0] == 33071
        st, _, _, raw = http_req(http_port, "GET", "/api/v2/admin/identity/inbox.aeds", headers=auth_hdrs)
        assert st == 200 and decode_aeds(raw)[0] == 32896

        # 13. Phase 3 E2E: Native Publication Proofs v2, Signed Appearance, Sandboxed Plugin Preview,
        #     Full Comment Moderation + Step-Up + Author Self-Management + Root PoW Policy + All Offline CLI Commands
        # 13a) Native Publication Proofs v2 endpoints + CLI checkpoint & transparency verify
        st, _, _, raw = http_req(http_port, "GET", "/integrity/v2/keys.json")
        assert st == 200 and json.loads(raw)["keys"][0]["keyId"] == "key-v1"
        st, _, _, raw = http_req(http_port, "GET", "/integrity/v2/log/head.json")
        assert st == 200
        log_head = json.loads(raw)
        assert log_head["seq"] >= 2 and len(log_head["signatureHex"]) == 128

        # Look up publication_id for art_id
        pub_id_str = subprocess.run(
            [str(PG_BIN / "psql"), "-h", str(tmpdir), "-p", str(pg_port), "-U", "fsus_app", "-d", "fsusblog_v3", "-tAc", f"SELECT publication_id FROM public.article_publication WHERE article_id = {art_id}"],
            env={**pg_env, "PGPASSWORD": "Scram#V3!Secret99"}, check=True, capture_output=True, text=True).stdout.strip()
        pub_id = int(pub_id_str)
        st, _, _, raw = http_req(http_port, "GET", f"/integrity/v2/article/{art_id}/{pub_id}/daily-proof.json")
        assert st == 200 and json.loads(raw)["keyId"] == "key-v1"
        st, _, _, raw = http_req(http_port, "GET", f"/integrity/v2/article/{art_id}/{pub_id}/rights.json")
        assert st == 200 and json.loads(raw)["articleId"] == art_id

        can_out = json.loads(subprocess.run([str(BIN_DIR / "fsusblog-cli"), "publication-canonical", "verify"], env=env, check=True, capture_output=True, text=True).stdout)
        assert can_out["ok"] is True and can_out["canonicalVerified"] >= 2 and can_out["canonicalMismatched"] == 0
        cp_out = json.loads(subprocess.run([str(BIN_DIR / "fsusblog-cli"), "publication-transparency", "checkpoint-daily"], env=env, check=True, capture_output=True, text=True).stdout)
        assert cp_out["ok"] is True and cp_out["seq"] >= 2
        tr_ver = json.loads(subprocess.run([str(BIN_DIR / "fsusblog-cli"), "publication-transparency", "verify"], env=env, check=True, capture_output=True, text=True).stdout)
        assert tr_ver["ok"] is True and tr_ver["entryCount"] >= 2
        st, _, _, raw = http_req(http_port, "GET", "/integrity/v2/checkpoints/head.json")
        assert st == 200 and json.loads(raw)["seq"] == cp_out["seq"]

        # 13b) Signed Appearance System (State + Catalog + PoW + Step-Up + Apply + /site-appearance/current.css)
        st, _, _, raw = http_req(http_port, "GET", "/api/v2/admin/identity/appearance.aeds", headers=auth_hdrs)
        assert st == 200 and decode_aeds(raw)[0] == 32936
        st, _, _, raw = http_req(http_port, "GET", "/api/v2/admin/identity/appearance/catalog.aeds", headers=auth_hdrs)
        assert st == 200 and decode_aeds(raw)[0] == 32937 and theme_digest.encode() in raw
        app_cmd = encode_aeds(32938, struct.pack("<q", 0) + aeds_text("") + aeds_text("") + aeds_text(theme_digest) + aeds_text("") + b"\x00")
        st, _, _, raw = http_req(http_port, "POST", "/api/v2/admin/identity/appearance/pow.aeds", b"", {**auth_hdrs, "X-Fsus-Pow-Client-Nonce": "0123456789abcdef0123456789abcdef"})
        assert st == 200
        app_pow = solve_pow_challenge(raw)
        st, _, _, raw = http_req(http_port, "POST", "/api/v2/admin/identity/appearance/step-up/begin.aeds", app_cmd, auth_hdrs)
        assert st == 200
        su_s, _, su_c = decode_passkey_login_begin(raw)
        st, _, _, raw = http_req(http_port, "POST", "/api/v2/admin/identity/appearance/step-up/complete.aeds", admin_key.make_assertion(su_s, su_c, discoverable=False), auth_hdrs)
        assert st == 200
        app_mfa = decode_mfa_challenge_result_proof(raw)
        st, _, _, raw = http_req(http_port, "POST", "/api/v2/admin/identity/appearance/apply.aeds", app_cmd, {**auth_hdrs, "X-Fsus-Pow-Proof": app_pow, "X-Fsus-Mfa-Proof": app_mfa})
        assert st == 200 and decode_aeds(raw)[0] == 240
        st, _, _, css_body = http_req(http_port, "GET", "/site-appearance/current.css")
        assert st == 200 and b"--fsus-accent: #1a56db" in css_body

        # 13c) Sandboxed Plugin Preview Endpoint (ad-hoc + V2 3-phase consent)
        plugin_src = b'export default { id: "preview", hooks: { "markdown.render.before": (ctx) => ctx.payload + "\\n\\n<!-- plugin-ok -->" } };'
        st, _, _, preview_md = http_req(http_port, "POST", f"/api/v2/authoring/draft/{art_id}/plugin-preview.md?pluginId=preview", plugin_src, {**auth_hdrs, "Content-Type": "text/javascript"})
        assert st == 200 and b"<!-- plugin-ok -->" in preview_md, f"Plugin preview failed: {st} {preview_md[:120]!r}"
        st, chdrs, _, _ = http_req(http_port, "POST", f"/api/v2/authoring/draft/{art_id}/plugin-preview.md?revision={cur_rev + 2}&consent=1", b"", auth_hdrs)
        assert st == 204 and len(chdrs.get("x-fsus-plugin-consent", "")) == 64
        st, phdrs, _, pbody = http_req(http_port, "POST", f"/api/v2/authoring/draft/{art_id}/plugin-preview.md?revision={cur_rev + 2}", b"", {**auth_hdrs, "X-Fsus-Plugin-Consent": chdrs["x-fsus-plugin-consent"]})
        assert st == 200 and "text/plain" in phdrs.get("content-type", "") and len(pbody) > 0

        # 13d) Full Reader Comment Submit (PoW) -> Admin Claim -> Admin Moderation Step-Up -> Decision -> Context/Thread/Report/AuthorEdit/Delete + Root PoW Policy
        reader_mut = {**base_mut, "Cookie": cookie_header(reader_jar)}
        st, _, _, raw = http_req(http_port, "POST", "/api/v2/comments/pow-challenge.aeds", b"", {**reader_mut, "X-Fsus-Pow-Client-Nonce": "0123456789abcdef0123456789abcdef"})
        assert st == 200
        c_pow = solve_pow_challenge(raw)
        c_sub = encode_aeds(32792, struct.pack("<iq", art_id, pub_id) + uuid.uuid4().bytes + b"\x01" + aeds_text("ReaderOne") + aeds_text("Phase 3 comment body!"))
        st, _, _, raw = http_req(http_port, "POST", "/api/v2/comments/submit.aeds", c_sub, {**reader_mut, "X-Fsus-Pow-Proof": c_pow})
        assert st == 200 and decode_aeds(raw)[0] == 32793
        _, new_cid, _, _ = struct.unpack_from("<iqib", decode_aeds(raw)[1], 0)

        # Claim -> StepUp Begin + Complete -> Decision (without step-up must 428!)
        st, _, _, raw = http_req(http_port, "POST", "/api/v2/admin/identity/comments/claim.aeds", encode_aeds(32867, struct.pack("<iq", art_id, new_cid)), auth_hdrs)
        assert st == 200 and decode_aeds(raw)[0] == 32868
        cl_pay = decode_aeds(raw)[1]
        _, _, cver = struct.unpack_from("<iqq", cl_pay, 0)
        tok_len = struct.unpack_from("<I", cl_pay, 20)[0]
        claim_tok = cl_pay[24:24 + tok_len].decode("utf-8")
        cl_gen, cl_ver = struct.unpack_from("<qq", cl_pay, 24 + tok_len)

        mod_dec = encode_aeds(32869, struct.pack("<iqii", art_id, new_cid, 0, 1) + aeds_text("Looks clean") + struct.pack("<q", cver) + aeds_text(claim_tok) + struct.pack("<qq", cl_gen, cl_ver))
        st, _, _, _ = http_req(http_port, "POST", "/api/v2/admin/identity/comments/decision.aeds", mod_dec, auth_hdrs)
        assert st == 428, f"AdminModerationDecision without step-up proof must return 428, got {st}"

        mod_intent = encode_aeds(32866, struct.pack("<iqii", art_id, new_cid, 0, 1) + aeds_text("Looks clean"))
        st, _, _, raw = http_req(http_port, "POST", "/api/v2/admin/identity/comments/step-up/begin.aeds", mod_intent, auth_hdrs)
        assert st == 200
        su_s, _, su_c = decode_passkey_login_begin(raw)
        st, _, _, raw = http_req(http_port, "POST", "/api/v2/admin/identity/step-up/passkey/complete.aeds", admin_key.make_assertion(su_s, su_c, discoverable=False), auth_hdrs)
        assert st == 200
        mod_mfa = decode_mfa_challenge_result_proof(raw)
        st, _, _, _ = http_req(http_port, "POST", "/api/v2/admin/identity/comments/decision.aeds", mod_dec, {**auth_hdrs, "X-Fsus-Mfa-Proof": mod_mfa})
        assert st == 200, f"AdminModerationDecision with step-up failed: {st}"

        # CommentContext, CommentThread, CommentReport, CommentAuthorEligibility/Challenge/Edit/Delete
        st, _, _, raw = http_req(http_port, "GET", f"/api/binary/comment/{art_id}/context/{new_cid}")
        assert st == 200 and decode_aeds(raw)[0] == 210
        st, _, _, raw = http_req(http_port, "GET", f"/api/binary/comment/{art_id}/thread/{new_cid}")
        assert st == 200 and decode_aeds(raw)[0] == 8
        st, _, _, raw = http_req(http_port, "GET", f"/api/binary/comment/{art_id}/children/{new_cid}")
        assert st == 200 and decode_aeds(raw)[0] == 209
        rep_req = encode_aeds(223, json.dumps({"reasonCode": "spam", "detail": "test report"}).encode())
        st, _, _, raw = http_req(http_port, "POST", f"/api/v2/comments/{art_id}/{new_cid}/report.aeds", rep_req, reader_mut)
        assert st == 200 and decode_aeds(raw)[0] == 224

        elig_req = encode_aeds(32940, struct.pack("<iq", 1, new_cid))
        st, _, _, raw = http_req(http_port, "POST", f"/api/v2/comments/{art_id}/author/eligibility.aeds", elig_req, reader_mut)
        assert st == 200 and decode_aeds(raw)[0] == 32941
        st, _, _, raw = http_req(http_port, "POST", f"/api/binary/comment/{new_cid}/author/challenge", encode_aeds(215, b'{"purpose":"edit"}'), reader_mut)
        assert st == 200
        edit_ch = json.loads(decode_aeds(raw)[1])["challenge"]
        st, _, _, raw = http_req(http_port, "POST", f"/api/binary/comment/{new_cid}/author/edit", encode_aeds(217, json.dumps({"challenge": edit_ch, "content": "Edited Phase 3 comment!"}).encode()), reader_mut)
        assert st == 200 and json.loads(decode_aeds(raw)[1])["code"] == "ok"
        st, _, _, raw = http_req(http_port, "POST", f"/api/binary/comment/{new_cid}/author/challenge", encode_aeds(215, b'{"purpose":"delete"}'), reader_mut)
        assert st == 200
        del_ch = json.loads(decode_aeds(raw)[1])["challenge"]
        st, _, _, raw = http_req(http_port, "POST", f"/api/binary/comment/{new_cid}/author/delete", encode_aeds(219, json.dumps({"challenge": del_ch}).encode()), reader_mut)
        assert st == 200 and json.loads(decode_aeds(raw)[1])["code"] == "ok"

        # Root Comment PoW Policy (Get -> StepUp Begin/Complete -> Apply)
        st, _, _, raw = http_req(http_port, "GET", "/api/v2/admin/identity/operations/risk-readiness/root-comment-proof.aeds", headers=auth_hdrs)
        assert st == 200 and decode_aeds(raw)[0] == 33008
        ppay = decode_aeds(raw)[1]
        p_gen = struct.unpack_from("<q", ppay, 0)[0]
        p_dlen = struct.unpack_from("<I", ppay, 8)[0]
        p_dig = ppay[12:12 + p_dlen].decode("utf-8")
        pow_cmd = encode_aeds(33009, struct.pack("<q", p_gen) + aeds_text(p_dig) + struct.pack("<ib", 90, 0))
        st, _, _, raw = http_req(http_port, "POST", "/api/v2/admin/identity/operations/risk-readiness/root-comment-proof/step-up/begin.aeds", pow_cmd, auth_hdrs)
        assert st == 200
        su_s, _, su_c = decode_passkey_login_begin(raw)
        st, _, _, raw = http_req(http_port, "POST", "/api/v2/admin/identity/operations/risk-readiness/root-comment-proof/step-up/complete.aeds", admin_key.make_assertion(su_s, su_c, discoverable=False), auth_hdrs)
        assert st == 200
        pow_mfa = decode_mfa_challenge_result_proof(raw)
        st, _, _, raw = http_req(http_port, "POST", "/api/v2/admin/identity/operations/risk-readiness/root-comment-proof/apply.aeds", pow_cmd, {**auth_hdrs, "X-Fsus-Mfa-Proof": pow_mfa})
        assert st == 200 and decode_aeds(raw)[0] == 33008

        # 13e) Offline CLI Commands Verification (site-subscription issue-cancel -> real cancel!, responsibility, backup measure, extension, public-media, notify)
        can_tok = json.loads(subprocess.run([str(BIN_DIR / "fsusblog-cli"), "site-subscription", "issue-cancel", "reader@example.com", "2"], env=env, check=True, capture_output=True, text=True).stdout)["cancelProof"]
        st, _, _, _ = http_req(http_port, "POST", "/api/v2/subscription/cancel.aeds", sub_frame, {**base_mut, "X-Fsus-Subscription-Proof": can_tok})
        assert st == 200
        now_en = subprocess.run(
            [str(PG_BIN / "psql"), "-h", str(tmpdir), "-p", str(pg_port), "-U", "fsus_app", "-d", "fsusblog_v3", "-tAc", "SELECT COUNT(*) FROM public.site_subscription WHERE enabled"],
            env={**pg_env, "PGPASSWORD": "Scram#V3!Secret99"}, check=True, capture_output=True, text=True).stdout.strip()
        assert now_en == "0", f"Valid CLI cancelProof must cancel subscription (got enabled={now_en})"

        resp_cli = json.loads(subprocess.run([str(BIN_DIR / "fsusblog-cli"), "article-responsibility", "record", str(art_id), str(cur_rev + 1), "Editorial", "Primary review", "REF-001"], env=env, check=True, capture_output=True, text=True).stdout)
        assert resp_cli["snapshotId"] > 0
        st, _, _, raw = http_req(http_port, "GET", f"/integrity/article/{art_id}/responsibility.json")
        assert st == 200 and json.loads(raw)["responsibleParty"] == "Editorial"

        bm_out = json.loads(subprocess.run([str(BIN_DIR / "fsusblog-cli"), "backup", "measure"], env=env, check=True, capture_output=True, text=True).stdout)
        assert bm_out["tableCount"] == 182 and len(bm_out["manifestSha256"]) == 64
        pm_out = json.loads(subprocess.run([str(BIN_DIR / "fsusblog-cli"), "article-public-media", "verify"], env=env, check=True, capture_output=True, text=True).stdout)
        assert pm_out["ok"] is True
        ext_out = json.loads(subprocess.run([str(BIN_DIR / "fsusblog-cli"), "extension", "init"], env=env, check=True, capture_output=True, text=True).stdout)
        assert ext_out["initialized"] is True
        ntf_out = json.loads(subprocess.run([str(BIN_DIR / "fsusblog-cli"), "notify", "lyuao_v3", "System Check", "All systems nominal"], env=env, check=True, capture_output=True, text=True).stdout)
        assert ntf_out["sequence"] >= 1

        # 14. Phase 5 E2E: V1 Content Filter (FlatAcAutomaton + TC/SC), Anti-Spam, Legal Region Policy,
        #     RFC 9474 Blind RSA-PSS Anonymous Credential -> Credential-Free Ticket -> Anonymous Comment -> Governance
        # 14a) Load sensitive dictionary ("违禁词") + reload -> test TC input "這是違禁詞" is blocked!
        dict_body = encode_aeds(240, json.dumps({"id": "sens-v1", "kind": "sensitive", "name": "Sensitive", "content": "违禁词\nspamtoken"}).encode())
        st, _, _, raw = http_req(http_port, "POST", "/api/binary/author/moderation/dictionaries/reload", dict_body, auth_hdrs)
        assert st == 200 and json.loads(decode_aeds(raw)[1])["reloaded"] is True
        prev_req = encode_aeds(240, json.dumps({"text": "這是一條包含違禁詞的測試", "articleId": art_id, "regionCode": "CN"}).encode())
        st, _, _, raw = http_req(http_port, "POST", "/api/binary/author/moderation/replay/preview", prev_req, auth_hdrs)
        assert st == 200
        prev_res = json.loads(decode_aeds(raw)[1])
        assert prev_res["blocked"] is True and len(prev_res["matchedSensitive"]) >= 1

        # 14b) Region legal policy + effective policy
        reg_req = encode_aeds(240, json.dumps({"regionCode": "EU", "commentMode": "moderated", "requirePreModeration": True, "allowAnonymous": True}).encode())
        st, _, _, raw = http_req(http_port, "POST", "/api/binary/author/moderation/runtime/region-state", reg_req, auth_hdrs)
        assert st == 200
        st, _, _, raw = http_req(http_port, "GET", "/api/binary/author/moderation/effective-policy/EU", headers=auth_hdrs)
        assert st == 200 and json.loads(decode_aeds(raw)[1])["regionCode"] == "EU"

        # 14c) ZK Anonymous Credential Root, Circuit, Blind Issuer + Real RFC 9474 Blind RSA-PSS Issuance -> Anonymous Comment!
        st, _, _, raw = http_req(http_port, "GET", "/api/binary/anonymous-credential/root")
        assert st == 200 and json.loads(decode_aeds(raw)[1])["circuitId"] == "fsus.anonymous.comment.v5"
        st, _, _, raw = http_req(http_port, "GET", "/api/binary/anonymous-credential/circuit")
        assert st == 200 and json.loads(decode_aeds(raw)[1])["curve"] == "bn254"
        st, _, _, raw = http_req(http_port, "GET", "/api/binary/anonymous-credential/blind-issuer")
        assert st == 200
        bi = json.loads(decode_aeds(raw)[1])
        n_int = int(bi["nHex"], 16)
        e_int = int(bi["eHex"], 16)
        mod_bytes = bi["modBytes"]
        em_bits = n_int.bit_length() - 1
        em_len = (em_bits + 7) // 8

        # Pure-Python EMSA-PSS-SHA256 + RFC 9474 blinding
        cred_msg = b"fsus.anonymous.comment.v5:epoch=1:cred=test001"
        m_hash = hashlib.sha256(cred_msg).digest()
        pss_salt = os.urandom(32)
        h_pss = hashlib.sha256(b"\x00" * 8 + m_hash + pss_salt).digest()
        db_len = em_len - 32 - 1
        db = b"\x00" * (db_len - 33) + b"\x01" + pss_salt
        mask = b"".join(hashlib.sha256(h_pss + struct.pack(">I", c)).digest() for c in range((db_len + 31) // 32))[:db_len]
        masked_db = bytearray(a ^ b for a, b in zip(db, mask))
        unused = 8 * em_len - em_bits
        if unused > 0:
            masked_db[0] &= (0xFF >> unused)
        em = bytes(masked_db) + h_pss + b"\xbc"
        m_int = int.from_bytes(em, "big")
        r_blind = 133713371337
        blinded_int = (m_int * pow(r_blind, e_int, n_int)) % n_int
        blinded_hex = blinded_int.to_bytes(mod_bytes, "big").hex()

        st, _, _, raw = http_req(http_port, "POST", "/api/binary/anonymous-credential/blind-issue", encode_aeds(240, json.dumps({"blindedMessageHex": blinded_hex}).encode()), reader_mut)
        assert st == 200
        bi_res = json.loads(decode_aeds(raw)[1])
        z_int = int(bi_res["blindSignatureHex"], 16)
        unblinded_sig = ((z_int * pow(r_blind, -1, n_int)) % n_int).to_bytes(mod_bytes, "big").hex()

        # Verify credential-free invariant: passing Cookie to anonymous-ticket MUST be rejected (400)!
        nul_hex = hashlib.sha256(b"nullifier-art1-anon1").hexdigest()
        tkt_req = encode_aeds(240, json.dumps({
            "articleId": art_id, "epoch": 1, "scope": f"comment:v1:article:{art_id}:top",
            "nullifierHash": nul_hex, "credentialMessage": cred_msg.decode(), "credentialSignatureHex": unblinded_sig,
        }).encode())
        st, _, _, _ = http_req(http_port, "POST", "/api/binary/comment/anonymous-ticket", tkt_req, reader_mut)
        assert st == 400, f"Anonymous ticket MUST reject requests carrying Cookie, got {st}"

        # Without Cookie -> succeeds and issues HMAC-signed anonymous ticket!
        st, _, _, raw = http_req(http_port, "POST", "/api/binary/comment/anonymous-ticket", tkt_req, base_mut)
        assert st == 200
        anon_ticket = json.loads(decode_aeds(raw)[1])["ticket"]

        # Submit credential-free anonymous comment!
        anon_sub = encode_aeds(240, json.dumps({
            "ticket": anon_ticket, "body": "Zero-knowledge anonymous comment in V3!",
            "displayName": "AnonScholar", "managementPublicKeyHex": "11" * 32,
        }).encode())
        st, _, _, raw = http_req(http_port, "POST", "/api/binary/comment/anonymous", anon_sub, base_mut)
        assert st == 200 and json.loads(decode_aeds(raw)[1])["commentId"] > 0

        # Admin anonymous governance: status + nullifier block + credential revoke + full revocation snapshot
        st, _, _, raw = http_req(http_port, "GET", "/api/binary/admin/anonymous-governance/status", headers=auth_hdrs)
        assert st == 200 and json.loads(decode_aeds(raw)[1])["nullifierTotal"] >= 1
        st, _, _, raw = http_req(http_port, "POST", "/api/binary/admin/anonymous-governance/credentials/revoke", encode_aeds(240, json.dumps({"epoch": 1, "credentialHash": "aa" * 32}).encode()), auth_hdrs)
        assert st == 200
        rev_res = json.loads(decode_aeds(raw)[1])
        st, _, _, raw = http_req(http_port, "GET", f"/api/binary/anonymous-credential/revocation/1/{rev_res['revocationVersion']}/{rev_res['revocationRoot']}/full.aeds")
        assert st == 200

        # 15. Phase 6 E2E: 8-Provider Security Challenge, WAF Pre-Route Shield, Anti-Spoof Crawler, CSP Report & Hash-Chained Audit Log
        # 15a) pow_sha256 issue -> real SHA-256 solve -> verify -> replay rejected (409)
        st, _, _, raw = http_req(http_port, "POST", "/api/binary/security/challenge", encode_aeds(240, json.dumps({"provider": "pow_sha256", "scope": "e2e", "difficulty": 8}).encode()), base_mut)
        assert st == 200
        pow_c = json.loads(decode_aeds(raw)[1])
        pow_nonce = 0
        while True:
            h = hashlib.sha256(f"{pow_c['salt']}:{pow_nonce}".encode()).digest()
            if h[0] == 0:
                break
            pow_nonce += 1
        st, _, _, raw = http_req(http_port, "POST", "/api/binary/security/challenge/verify", encode_aeds(240, json.dumps({"challengeId": pow_c["challengeId"], "nonce": str(pow_nonce)}).encode()), base_mut)
        assert st == 200 and json.loads(decode_aeds(raw)[1])["verified"] is True
        st, _, _, _ = http_req(http_port, "POST", "/api/binary/security/challenge/verify", encode_aeds(240, json.dumps({"challengeId": pow_c["challengeId"], "nonce": str(pow_nonce)}).encode()), base_mut)
        assert st == 409, f"Consumed challenge replay must fail 409, got {st}"

        # 15b) pospace_argon2id_v1, human_read_proof_v1, perception_micro_interaction_v2, perception_localization_v2, perception_character_v3 (+ WAV & cancel), admin_passkey_step_up_v1
        st, _, _, raw = http_req(http_port, "POST", "/api/binary/security/challenge", encode_aeds(240, json.dumps({"provider": "pospace_argon2id_v1"}).encode()), base_mut)
        assert st == 200 and json.loads(decode_aeds(raw)[1])["memoryKiB"] == 32

        st, _, _, raw = http_req(http_port, "POST", "/api/binary/security/challenge", encode_aeds(240, json.dumps({"provider": "human_read_proof_v1"}).encode()), base_mut)
        assert st == 200
        hr_id = json.loads(decode_aeds(raw)[1])["challengeId"]
        st, _, _, _ = http_req(http_port, "POST", "/api/binary/security/challenge/verify", encode_aeds(240, json.dumps({"challengeId": hr_id, "dwellMs": 100, "scrollRatio": 0.05}).encode()), base_mut)
        assert st == 401
        st, _, _, raw = http_req(http_port, "POST", "/api/binary/security/challenge/verify", encode_aeds(240, json.dumps({"challengeId": hr_id, "dwellMs": 1500, "scrollRatio": 0.6}).encode()), base_mut)
        assert st == 200 and json.loads(decode_aeds(raw)[1])["verified"] is True

        st, _, _, raw = http_req(http_port, "POST", "/api/binary/security/challenge", encode_aeds(240, json.dumps({"provider": "perception_micro_interaction_v2"}).encode()), base_mut)
        assert st == 200
        mi = json.loads(decode_aeds(raw)[1])
        st, _, _, raw = http_req(http_port, "POST", "/api/binary/security/challenge/verify", encode_aeds(240, json.dumps({"challengeId": mi["challengeId"], "offsetPx": mi["targetOffsetPx"], "durationMs": 320}).encode()), base_mut)
        assert st == 200 and json.loads(decode_aeds(raw)[1])["verified"] is True

        st, _, _, raw = http_req(http_port, "POST", "/api/binary/security/challenge", encode_aeds(240, json.dumps({"provider": "perception_localization_v2"}).encode()), base_mut)
        assert st == 200
        loc = json.loads(decode_aeds(raw)[1])
        assert "<svg" in loc["svg"] and "_targetX" not in loc and "_targetY" not in loc

        st, _, _, raw = http_req(http_port, "POST", "/api/binary/security/challenge", encode_aeds(240, json.dumps({"provider": "perception_character_v3"}).encode()), base_mut)
        assert st == 200
        ch3 = json.loads(decode_aeds(raw)[1])
        assert "<svg" in ch3["svg"] and ch3["audioWavBase64"].startswith("UklGR")
        st, _, _, raw = http_req(http_port, "POST", "/api/binary/security/challenge/cancel", encode_aeds(240, json.dumps({"challengeId": ch3["challengeId"]}).encode()), base_mut)
        assert st == 200 and json.loads(decode_aeds(raw)[1])["cancelled"] is True

        st, _, _, raw = http_req(http_port, "POST", "/api/binary/security/challenge", encode_aeds(240, json.dumps({"provider": "admin_passkey_step_up_v1"}).encode()), auth_hdrs)
        assert st == 200
        su_cid = json.loads(decode_aeds(raw)[1])["challengeId"]
        st, _, _, raw = http_req(http_port, "POST", "/api/binary/security/challenge/verify", encode_aeds(240, json.dumps({"challengeId": su_cid}).encode()), auth_hdrs)
        assert st == 200 and json.loads(decode_aeds(raw)[1])["verified"] is True

        # 15c) CSP Report + Crawler Ranges Sync + Live Pre-Route WAF Rule Blocking + Anti-Spoof Simulation + Cleanup
        st, _, _, _ = http_req(http_port, "POST", "/api/security/csp-report", b'{"csp-report":{"violated-directive":"script-src"}}', {**base_mut, "Content-Type": "application/csp-report"})
        assert st == 204
        st, _, _, raw = http_req(http_port, "POST", "/api/binary/admin/security/anti-crawler/crawler-ranges/sync", encode_aeds(240, b"{}"), auth_hdrs)
        assert st == 200 and json.loads(decode_aeds(raw)[1])["count"] == 5

        waf_rule_req = encode_aeds(240, json.dumps({
            "id": "block-evil-ua", "name": "Block EvilScraper", "priority": 10, "action": "block", "enabled": True,
            "match": {"pathPrefix": "/api/binary/article", "uaContains": "evilscraper"},
        }).encode())
        st, _, _, raw = http_req(http_port, "POST", "/api/binary/admin/security/anti-crawler/rules", waf_rule_req, auth_hdrs)
        assert st == 200 and json.loads(decode_aeds(raw)[1])["saved"] is True

        st, hdrs_waf, _, _ = http_req(http_port, "GET", "/api/binary/article/hot/10.aeds", headers={"User-Agent": "EvilScraper/2.0"})
        assert st == 403 and hdrs_waf.get("x-fsus-waf-rule") == "block-evil-ua", f"WAF must block EvilScraper, got {st} {hdrs_waf}"
        st, _, _, _ = http_req(http_port, "GET", "/api/binary/article/hot/10.aeds", headers={"User-Agent": "Mozilla/5.0"})
        assert st == 200

        # Anti-spoof simulation: fake Googlebot blocked, real Googlebot 66.249.66.1 allowed
        st, _, _, raw = http_req(http_port, "POST", "/api/binary/admin/security/anti-crawler/simulate", encode_aeds(240, json.dumps({"path": "/api/binary/article/hot/10.aeds", "ip": "203.0.113.5", "userAgent": "Googlebot/2.1"}).encode()), auth_hdrs)
        assert st == 200 and json.loads(decode_aeds(raw)[1])["blocked"] is True
        st, _, _, raw = http_req(http_port, "POST", "/api/binary/admin/security/anti-crawler/simulate", encode_aeds(240, json.dumps({"path": "/api/binary/article/hot/10.aeds", "ip": "66.249.66.1", "userAgent": "Googlebot/2.1"}).encode()), auth_hdrs)
        assert st == 200 and json.loads(decode_aeds(raw)[1])["blocked"] is False

        st, _, _, raw = http_req(http_port, "DELETE", "/api/binary/admin/security/anti-crawler/rules/block-evil-ua", headers=auth_hdrs)
        assert st == 200 and json.loads(decode_aeds(raw)[1])["deleted"] is True
        st, _, _, _ = http_req(http_port, "GET", "/api/binary/article/hot/10.aeds", headers={"User-Agent": "EvilScraper/2.0"})
        assert st == 200

        st, _, _, raw = http_req(http_port, "GET", "/api/binary/admin/security/overview", headers=auth_hdrs)
        assert st == 200 and json.loads(decode_aeds(raw)[1])["requestsBlocked"] >= 1

        # 15d) Tamper-Evident Hash-Chained + HMAC Audit Log & Checkpoint
        st, _, _, raw = http_req(http_port, "GET", "/api/binary/author/audit/summary", headers=auth_hdrs)
        assert st == 200
        aud_sum = json.loads(decode_aeds(raw)[1])
        assert aud_sum["totalEntries"] >= 2 and aud_sum["latestSeq"] >= 2 and len(aud_sum["tipSha256"]) == 64
        st, _, _, raw = http_req(http_port, "GET", f"/api/binary/author/audit/{aud_sum['latestSeq']}/verify", headers=auth_hdrs)
        assert st == 200
        aud_ver = json.loads(decode_aeds(raw)[1])
        assert aud_ver["verified"] is True and aud_ver["chainValid"] is True and aud_ver["hmacValid"] is True and aud_ver["brokenAtSeq"] == 0
        st, _, _, raw = http_req(http_port, "POST", "/api/binary/author/audit/checkpoint", encode_aeds(240, b"{}"), auth_hdrs)
        assert st == 200 and json.loads(decode_aeds(raw)[1])["checkpointId"] >= 1

        # 16. Phase 7 E2E: Cluster/Fence/Read-Only Circuit Breaker, RUM/Stats/Analytics, JS+Lua 5.4 Plugins,
        #     Themes/Fonts/Customization, Bulk ZIP Export/Import, Templates/Pins/Prepublish/Preview/Locale,
        #     Vault Sync, Navigation Snapshot/AOT & Pure-Std SQLite3 Legacy Migration CLI
        # 16a) Cluster, Deployment Activation & Live Read-Only Circuit Breaker Fence
        st, _, _, raw = http_req(http_port, "GET", "/api/binary/author/ops/cluster/nodes", headers=auth_hdrs)
        assert st == 200 and len(json.loads(decode_aeds(raw)[1])["nodes"]) >= 1
        st, _, _, raw = http_req(http_port, "GET", "/api/binary/author/ops/cluster/status", headers=auth_hdrs)
        assert st == 200 and json.loads(decode_aeds(raw)[1])["leaseCurrent"] is True
        st, _, _, raw = http_req(http_port, "POST", "/api/ops/deployment/activate", encode_aeds(240, json.dumps({"releaseId": "v3-rel-2", "version": "3.0.0"}).encode()), auth_hdrs)
        assert st == 200 and json.loads(decode_aeds(raw)[1])["activated"] is True

        # Toggle Read-Only Circuit Breaker ON -> public write blocked 503 -> toggle OFF -> restored 200!
        st, _, _, raw = http_req(http_port, "POST", "/api/ops/deployment/fence/toggle-readonly", encode_aeds(240, json.dumps({"readOnly": True}).encode()), auth_hdrs)
        assert st == 200 and json.loads(decode_aeds(raw)[1])["circuitBreakerActive"] is True
        rum_payload = json.dumps({"route": f"/article/{art_id}", "lcpMs": 420.5, "inpMs": 18.0, "cls": 0.012, "ttfbMs": 32.0, "region": "CN"}).encode()
        st, _, _, _ = http_req(http_port, "POST", "/api/binary/telemetry/rum", rum_payload, {**base_mut, "Content-Type": "application/json"})
        assert st == 503, f"Read-only circuit breaker must block public POST with 503, got {st}"
        st, _, _, raw = http_req(http_port, "POST", "/api/ops/deployment/fence/toggle-readonly", encode_aeds(240, json.dumps({"readOnly": False}).encode()), auth_hdrs)
        assert st == 200 and json.loads(decode_aeds(raw)[1])["circuitBreakerActive"] is False

        # 16b) RUM Telemetry, Public Stats, Regions, Recent Comments, Author Analytics, Cache/Health/Integrity
        st, _, _, raw = http_req(http_port, "POST", "/api/binary/telemetry/rum", rum_payload, {**base_mut, "Content-Type": "application/json"})
        assert st == 200 and json.loads(decode_aeds(raw)[1])["accepted"] is True
        st, hdrs, _, raw = http_req(http_port, "GET", "/api/binary/stats")
        stats = json.loads(decode_aeds(raw)[1])
        assert st == 200 and stats["publishedArticles"] >= 1 and "no-store" in hdrs["cache-control"]
        assert stats["totalReads"] == int(export_sql("SELECT COALESCE(SUM(views), 0) FROM public.article_read_total"))
        assert stats["approvedComments"] == int(export_sql("SELECT COUNT(*) FROM public.comment WHERE moderation_status=1 AND NOT deleted"))
        # Keep hidden fixtures newer than the feed cutoff so the test exercises filtering, not just LIMIT 20.
        export_sql(
            f"UPDATE public.comment SET created_at=clock_timestamp() WHERE article_id={art_id} AND id IN (102,103,200)"
        )
        st, hdrs, _, raw = http_req(http_port, "GET", "/api/binary/stats/recent-comments")
        recent = json.loads(decode_aeds(raw)[1])["comments"]
        assert st == 200 and "no-store" in hdrs["cache-control"] and recent
        expected_ids = export_sql(
            "SELECT c.article_id, c.id FROM public.comment c JOIN public.article a ON a.id=c.article_id "
            "WHERE c.moderation_status=1 AND NOT c.deleted AND NOT a.deleted AND a.published_revision IS NOT NULL "
            "AND NOT EXISTS (SELECT 1 FROM public.comment_blocked_region br WHERE br.article_id=c.article_id AND br.comment_id=c.id) "
            "ORDER BY c.created_at DESC, c.id DESC LIMIT 20"
        )
        recent_keys = [(entry["articleId"], entry["commentId"]) for entry in recent]
        assert recent_keys == [tuple(map(int, row.split("|"))) for row in expected_ids.splitlines()]
        assert set(recent_keys).isdisjoint({(art_id, 102), (art_id, 103), (art_id, 200)})

        st, hdrs, _, raw = http_req(http_port, "GET", "/api/binary/stats/regions")
        regions = json.loads(decode_aeds(raw)[1])["regions"]
        assert st == 200 and "no-store" in hdrs["cache-control"] and any(r["region"] == "CN" and r["hits"] >= 1 for r in regions)
        st, _, _, raw = http_req(http_port, "GET", "/api/binary/author/analytics", headers=auth_hdrs)
        assert st == 200
        an = json.loads(decode_aeds(raw)[1])
        assert an["rum"]["beacons"] >= 1 and an["rum"]["avgLcpMs"] > 100.0
        st, _, _, raw = http_req(http_port, "GET", "/api/binary/author/cache/diagnostics", headers=auth_hdrs)
        assert st == 200 and json.loads(decode_aeds(raw)[1])["publishedArticles"] >= 1
        st, _, _, raw = http_req(http_port, "POST", "/api/binary/author/cache/actions", encode_aeds(240, json.dumps({"action": "warm"}).encode()), auth_hdrs)
        assert st == 200 and json.loads(decode_aeds(raw)[1])["ok"] is True
        st, _, _, raw = http_req(http_port, "GET", "/api/ops/health/ready-detail", headers=auth_hdrs)
        assert st == 200 and json.loads(decode_aeds(raw)[1])["ok"] is True
        st, _, _, raw = http_req(http_port, "GET", "/api/binary/author/ops/backup", headers=auth_hdrs)
        assert st == 200 and json.loads(decode_aeds(raw)[1])["tableCount"] == 182
        st, _, _, raw = http_req(http_port, "GET", "/api/binary/author/ops/dangerous-operations/policy", headers=auth_hdrs)
        assert st == 200 and json.loads(decode_aeds(raw)[1])["requirePasskeyStepUp"] is True
        st, _, _, raw = http_req(http_port, "POST", "/api/binary/author/integrity/fix", encode_aeds(240, b"{}"), auth_hdrs)
        assert st == 200 and json.loads(decode_aeds(raw)[1])["healthy"] is True

        # 16c) JS + Lua 5.4 Plugin Platform + Verify V1 AI Assist is Excluded (404)
        st, _, _, _ = http_req(http_port, "POST", "/api/binary/author/ai-assist", encode_aeds(240, b"{}"), auth_hdrs)
        assert st == 404, f"V1 AI assist MUST remain excluded (404), got {st}"

        bad_hook = encode_aeds(240, json.dumps({"id": "bad", "runtime": "lua", "sourceCode": "return {}", "hooks": ["not.a.hook"]}).encode())
        st, _, _, _ = http_req(http_port, "POST", "/api/binary/author/plugins/install", bad_hook, auth_hdrs)
        assert st == 400

        js_src = 'export default { hooks: { "markdown.render.before": function(ctx) { return { transformed: (ctx.payload.text || "") + " [JS-OK]" }; } } };'
        st, _, _, raw = http_req(http_port, "POST", "/api/binary/author/plugins/install", encode_aeds(240, json.dumps({
            "id": "demo-js", "runtime": "js", "name": "Demo JS", "sourceCode": js_src,
            "hooks": ["markdown.render.before"], "capabilities": ["markdown.transform"],
        }).encode()), auth_hdrs)
        assert st == 200 and json.loads(decode_aeds(raw)[1])["installed"] is True
        st, _, _, raw = http_req(http_port, "POST", "/api/binary/author/plugins/demo-js/actions", encode_aeds(240, json.dumps({
            "action": "test-hook", "hook": "markdown.render.before", "payload": {"text": "Hello"},
        }).encode()), auth_hdrs)
        assert st == 200
        js_res = json.loads(decode_aeds(raw)[1])
        assert js_res["ok"] is True and "[JS-OK]" in js_res["resultJson"], f"JS plugin failed: {js_res}"

        lua_src = 'function on_hook(ctx) return { verdict = "ok", len = string.len(ctx.payload.body or "") } end'
        st, _, _, raw = http_req(http_port, "POST", "/api/binary/author/plugins/install", encode_aeds(240, json.dumps({
            "id": "demo-lua", "runtime": "lua", "name": "Demo Lua 5.4", "sourceCode": lua_src,
            "hooks": ["comment.submit.before"], "capabilities": ["comment.read"],
        }).encode()), auth_hdrs)
        assert st == 200 and json.loads(decode_aeds(raw)[1])["installed"] is True
        st, _, _, raw = http_req(http_port, "POST", "/api/binary/author/plugins/demo-lua/actions", encode_aeds(240, json.dumps({
            "action": "test-hook", "hook": "comment.submit.before", "payload": {"body": "Lua54Works"},
        }).encode()), auth_hdrs)
        assert st == 200
        lua_res = json.loads(decode_aeds(raw)[1])
        assert lua_res["ok"] is True and lua_res["instructionsUsed"] > 0 and "10" in lua_res["resultJson"], f"Lua plugin failed: {lua_res}"

        # 16d) Theme Registry (XSS CSS scan) + Font Registry + Versioned Customization Profiles
        st, _, _, _ = http_req(http_port, "POST", "/api/binary/author/ops/themes/registry", encode_aeds(240, json.dumps({
            "id": "evil-theme", "css": "body { background: url(javascript:alert(1)); }",
        }).encode()), auth_hdrs)
        assert st == 400, f"Unsafe theme CSS must fail 400, got {st}"
        st, _, _, raw = http_req(http_port, "POST", "/api/binary/author/ops/themes/registry", encode_aeds(240, json.dumps({
            "id": "scholar-dark", "version": "1.0.0", "css": ":root { --fsus-accent: #1d4ed8; }",
        }).encode()), auth_hdrs)
        assert st == 200 and len(json.loads(decode_aeds(raw)[1])["sha256"]) == 64
        st, _, _, raw = http_req(http_port, "POST", "/api/binary/author/ops/themes/activations", encode_aeds(240, json.dumps({"themeId": "scholar-dark"}).encode()), auth_hdrs)
        assert st == 200 and json.loads(decode_aeds(raw)[1])["activatedThemeId"] == "scholar-dark"
        st, _, _, raw = http_req(http_port, "POST", "/api/binary/author/ops/fonts/registry", encode_aeds(240, json.dumps({"id": "inter-v4", "family": "Inter"}).encode()), auth_hdrs)
        assert st == 200
        st, _, _, raw = http_req(http_port, "POST", "/api/binary/author/ops/customization/profiles", encode_aeds(240, json.dumps({"id": "main-site", "name": "Main", "draft": {"density": "compact"}}).encode()), auth_hdrs)
        assert st == 200
        st, _, _, raw = http_req(http_port, "POST", "/api/binary/author/ops/customization/profiles/main-site/publish", encode_aeds(240, json.dumps({"changeset": {"density": "compact"}}).encode()), auth_hdrs)
        assert st == 200 and json.loads(decode_aeds(raw)[1])["version"] == 1

        # 16e) Bulk Content ZIP Export/Import, Templates, Pins, Prepublish Check, Preview, Locale, Vault Sync & AOT
        bulk_export = "/api/binary/author/content/export"
        st, _, _, _ = http_req(http_port, "GET", bulk_export)
        assert st == 401, f"Anonymous bulk export must be denied: {st}"
        st, headers, _, zraw = http_req(http_port, "GET", bulk_export, headers=auth_hdrs)
        assert st == 200 and zraw[:4] == b"PK\x03\x04"
        assert headers["content-type"] == "application/zip" and "no-store" in headers["cache-control"]
        assert headers["content-disposition"] == 'attachment; filename="fsusblog-export.zip"'
        with zipfile.ZipFile(io.BytesIO(zraw)) as zf:
            names = zf.namelist()
            manifest = json.loads(zf.read("manifest.json"))
            articles = manifest["articles"]
            assert [a["id"] for a in articles] == sorted({a["id"] for a in articles})
            assert names == [a["path"] for a in articles] + ["manifest.json"]
            assert any(a["id"] == art_id for a in articles)
            for exported in articles:
                article_id = exported["id"]
                assert exported["path"] == f"articles/{article_id}.md"
                st, _, _, individual = http_req(
                    http_port, "GET", f"/api/binary/author/articles/{article_id}/export", headers=auth_hdrs,
                )
                assert st == 200 and zf.read(exported["path"]) == individual
                assert f'title: "{exported["title"]}"'.encode("utf-8") in individual
                assert (b"published: true" if exported["published"] else b"published: false") in individual

        if h2_port is not None:
            output = tmpdir / "h2-export.zip"
            for request_headers, expected_status in (({}, 401), (auth_hdrs, 200)):
                curl_headers = [arg for item in request_headers.items() for arg in ("-H", f"{item[0]}: {item[1]}")]
                result = subprocess.run(
                    ["curl", "--http2-prior-knowledge", "--silent", "--show-error", "--noproxy", "*",
                     "--max-time", "5", "--output", str(output), "--write-out", "%{http_version} %{http_code}",
                     *curl_headers, f"http://127.0.0.1:{h2_port}{bulk_export}"],
                    capture_output=True, text=True, check=True, timeout=7,
                )
                assert result.stdout == f"2 {expected_status}", result.stdout
                if expected_status == 200:
                    with zipfile.ZipFile(output) as zf:
                        assert zf.namelist() == names and zf.testzip() is None
                        with zipfile.ZipFile(io.BytesIO(zraw)) as h1:
                            assert all(zf.read(name) == h1.read(name) for name in names if name != "manifest.json")
                            assert json.loads(zf.read("manifest.json"))["articles"] == articles

        if h2_port is not None and os.environ.get("FSUSBLOG_E2E_H2_BULK_QUEUE") == "1":
            verify_shared_bulk_queue(tmpdir, pg_port, pg_env, http_port, h2_port, auth_hdrs)

        st, _, _, raw = http_req(http_port, "POST", "/api/binary/author/articles/import", encode_aeds(240, json.dumps({
            "markdown": "---\ntitle: \"Imported Frontmatter\"\nsummary: \"From E2E\"\npublished: true\n---\n\n# Heading 1\nBody text here.",
        }).encode()), auth_hdrs)
        assert st == 200 and json.loads(decode_aeds(raw)[1])["importedCount"] == 1

        st, _, _, raw = http_req(http_port, "POST", "/api/binary/author/templates", encode_aeds(240, json.dumps({
            "id": "tpl-tech", "name": "Tech Note", "titleTemplate": "[Note] ", "bodyTemplate": "# Overview\n", "tags": ["cpp23"],
        }).encode()), auth_hdrs)
        assert st == 200 and json.loads(decode_aeds(raw)[1])["saved"] is True
        st, _, _, raw = http_req(http_port, "POST", f"/api/binary/author/articles/{art_id}/pin", encode_aeds(240, json.dumps({"pinOrder": 1}).encode()), auth_hdrs)
        assert st == 200 and json.loads(decode_aeds(raw)[1])["pinned"] is True
        st, _, _, raw = http_req(http_port, "GET", "/api/public/navigation-snapshot.aeds")
        assert st == 200 and art_id in json.loads(decode_aeds(raw)[1])["pinnedArticleIds"]
        st, _, _, _ = http_req(http_port, "DELETE", f"/api/binary/author/articles/{art_id}/pin", headers=auth_hdrs)
        assert st == 200
        st, _, _, raw = http_req(http_port, "GET", "/api/public/navigation-snapshot.aeds")
        assert st == 200 and art_id not in json.loads(decode_aeds(raw)[1])["pinnedArticleIds"]


        st, _, _, raw = http_req(http_port, "POST", "/api/binary/author/prepublish-check", encode_aeds(240, json.dumps({
            "title": "Clean Post", "body": "# Intro\nThis is a clean well-structured technical article body.",
        }).encode()), auth_hdrs)
        assert st == 200 and json.loads(decode_aeds(raw)[1])["passed"] is True
        st, _, _, raw = http_req(http_port, "POST", "/api/binary/author/prepublish-check", encode_aeds(240, json.dumps({
            "title": "Bad Post", "body": "# Intro\n這裡有違禁詞必須被攔截。",
        }).encode()), auth_hdrs)
        assert st == 200 and json.loads(decode_aeds(raw)[1])["passed"] is False and json.loads(decode_aeds(raw)[1])["sensitiveMatches"] >= 1

        st, _, _, raw = http_req(http_port, "POST", "/api/binary/author/preview", encode_aeds(240, json.dumps({"markdown": "# Title\nHello **V3**!"}).encode()), auth_hdrs)
        assert st == 200 and "<strong>V3</strong>" in json.loads(decode_aeds(raw)[1])["html"]
        st, _, sc_loc, raw = http_req(http_port, "PUT", "/api/binary/locale-preference", encode_aeds(240, json.dumps({"locale": "en-US"}).encode()), base_mut)
        assert st == 200 and any("fsus_locale=en-US" in c for c in sc_loc)

        vault_dir = tmpdir / "vault"
        vault_dir.mkdir(exist_ok=True)
        (vault_dir / "vault-note.md").write_text("---\ntitle: \"Vault Synced Note\"\npublished: true\n---\n\n# Vault\nSynced from disk!", encoding="utf-8")
        st, _, _, raw = http_req(http_port, "POST", "/api/binary/author/ops/vault/sync", encode_aeds(240, json.dumps({"vaultDir": str(vault_dir)}).encode()), auth_hdrs)
        assert st == 200 and json.loads(decode_aeds(raw)[1])["syncedNow"] == 1
        st, _, _, raw = http_req(http_port, "GET", "/internal/public-aot/manifest")
        assert st == 200 and len(json.loads(raw)["routes"]) >= 2
        st, _, _, raw = http_req(http_port, "GET", "/internal/public-aot/health")
        assert st == 200 and json.loads(raw)["ok"] is True

        # 16f) Pure-Std SQLite3 Binary B-Tree Legacy Migrator CLI (including >5KB overflow page payload!)
        legacy_db = tmpdir / "legacy_v1.sqlite3"
        long_overflow_body = "# Overflow Test\n" + ("Pure-std SQLite3 B-tree overflow page reconstruction! " * 140)
        sq = sqlite3.connect(str(legacy_db))
        sq.executescript("""
            CREATE TABLE Categories (Id INTEGER PRIMARY KEY, Name TEXT NOT NULL, Description TEXT);
            CREATE TABLE Tags (Id INTEGER PRIMARY KEY, Name TEXT NOT NULL, Description TEXT);
            CREATE TABLE Articles (Id INTEGER PRIMARY KEY, Title TEXT NOT NULL, Content TEXT NOT NULL, Summary TEXT, CategoryId INTEGER, IsPublished INTEGER);
            CREATE TABLE Comments (Id INTEGER PRIMARY KEY, ArticleId INTEGER NOT NULL, AuthorName TEXT, Content TEXT NOT NULL, IsApproved INTEGER);
        """)
        sq.execute("INSERT INTO Categories VALUES (1, 'Systems', 'Low-level systems'), (2, 'Crypto', 'ZK and pairings')")
        sq.execute("INSERT INTO Tags VALUES (1, 'pure-std', 'Zero deps'), (2, 'sqlite-btree', 'B-tree parser')")
        sq.execute("INSERT INTO Articles VALUES (10, 'Legacy V1 Short', 'Hello from V1 SQLite!', 'Short summary', 1, 1)")
        sq.execute("INSERT INTO Articles VALUES (11, 'Legacy V1 Overflow', ?, 'Long overflow summary', 2, 1)", (long_overflow_body,))
        sq.execute("INSERT INTO Comments VALUES (1, 10, 'AliceV1', 'Great V1 post!', 1), (2, 11, 'BobV1', 'Overflow works!', 1)")
        sq.commit()
        sq.close()

        mig_dry = json.loads(subprocess.run([str(BIN_DIR / "fsusblog-cli"), "migrate-legacy", "sqlite", str(legacy_db), "--dry-run"], env=env, check=True, capture_output=True, text=True).stdout)
        assert mig_dry["discoveredCategories"] == 2 and mig_dry["discoveredTags"] == 2 and mig_dry["discoveredArticles"] == 2 and mig_dry["discoveredComments"] == 2 and mig_dry["importedArticles"] == 0

        mig_run = json.loads(subprocess.run([str(BIN_DIR / "fsusblog-cli"), "migrate-legacy", "sqlite", str(legacy_db)], env=env, check=True, capture_output=True, text=True).stdout)
        assert mig_run["importedCategories"] == 2 and mig_run["importedTags"] == 2 and mig_run["importedArticles"] == 2 and mig_run["importedComments"] == 2
        got_ovf = subprocess.run(
            [str(PG_BIN / "psql"), "-h", str(tmpdir), "-p", str(pg_port), "-U", "fsus_app", "-d", "fsusblog_v3", "-tAc",
             "SELECT length(body) FROM public.article WHERE title = 'Legacy V1 Overflow'"],
            env={**pg_env, "PGPASSWORD": "Scram#V3!Secret99"}, check=True, capture_output=True, text=True).stdout.strip()
        assert int(got_ovf) == len(long_overflow_body), f"SQLite overflow payload mismatch: expected {len(long_overflow_body)}, got {got_ovf}"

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

        if probe_background:
            gate = None
            if probe_vault_isolation:
                # Stall only the disposable fixture's INSERT, not any scheduled publication.
                export_sql("""
                    CREATE FUNCTION public.e2e_vault_pause() RETURNS trigger LANGUAGE plpgsql AS $$
                    BEGIN
                        IF NEW.title = 'Background Vault Refresh' THEN
                            PERFORM pg_advisory_xact_lock(741950, 1);
                        END IF;
                        RETURN NEW;
                    END;
                    $$;
                    CREATE TRIGGER e2e_vault_pause BEFORE INSERT ON public.article
                    FOR EACH ROW EXECUTE FUNCTION public.e2e_vault_pause();
                """)
                gate = subprocess.Popen(
                    [str(PG_BIN / "psql"), "-h", str(tmpdir), "-p", str(pg_port), "-U", "fsus_app",
                     "-d", "fsusblog_v3", "-v", "ON_ERROR_STOP=1", "-q"],
                    env=pg_env, stdin=subprocess.PIPE, stdout=subprocess.DEVNULL, text=True,
                )

            def wait_vault_lock(granted, timeout):
                deadline = time.monotonic() + timeout
                while time.monotonic() < deadline:
                    if export_sql(
                        "SELECT EXISTS (SELECT 1 FROM pg_locks WHERE locktype='advisory' "
                        f"AND classid=741950 AND objid=1 AND granted={'true' if granted else 'false'})"
                    ) == "t":
                        return
                    time.sleep(0.1)
                raise AssertionError(f"Vault test advisory lock not observed (granted={granted})")

            def write_vault_note():
                (background_vault_dir / "refresh.md").write_text(
                    "---\ntitle: Background Vault Refresh\npublished: true\n---\nVerified from automatic vault sync.\n",
                    encoding="utf-8",
                )

            try:
                if gate:
                    gate.stdin.write("SELECT pg_advisory_lock(741950, 1);\n")
                    gate.stdin.flush()
                    wait_vault_lock(True, 3)
                    write_vault_note()
                    wait_vault_lock(False, 13)
                current_revision = int(export_sql(f"SELECT revision FROM public.article WHERE id = {art_id}"))
                due = int(time.time() * 1000)
                payload = struct.pack("<iq", art_id, current_revision) + uuid.uuid4().bytes + struct.pack("<q", due)
                st, _, _, schedule = http_req(
                    http_port, "POST", "/api/v2/authoring/schedule.aeds", encode_aeds(32826, payload), auth_hdrs,
                )
                assert st == 200 and decode_aeds(schedule)[0] == 32825, f"Could not schedule article: {st}"
                _, scheduled_revision = struct.unpack_from("<iq", decode_aeds(schedule)[1])
                for _ in range(48):
                    st, _, _, raw = http_req(http_port, "GET", f"/api/binary/article/{art_id}.aeds")
                    if st == 200:
                        detail = decode_aeds(raw)[1]
                        record_offset = struct.unpack_from("<i", detail, 12)[0]
                        published_revision = struct.unpack_from("<q", detail, record_offset + 48)[0]
                        if published_revision == scheduled_revision:
                            break
                    time.sleep(0.125)
                else:
                    raise AssertionError("Scheduled publication did not reach the public snapshot in the background")

                if gate:
                    wait_vault_lock(False, 1)
                    assert export_sql("SELECT COUNT(*) FROM public.article WHERE title='Background Vault Refresh'") == "0"
                    print("[vault-isolation] scheduled article visible while automatic Vault insert still paused")
            finally:
                if gate:
                    gate.stdin.close()
                    gate.wait(timeout=5)
            if not gate:
                write_vault_note()
            for _ in range(100):
                st, _, _, raw = http_req(http_port, "GET", "/api/binary/article/list/home/1/10.aeds")
                if st == 200 and b"Background Vault Refresh" in decode_aeds(raw)[1]:
                    break
                time.sleep(0.15)
            else:
                raise AssertionError("Periodic vault import did not reach the public snapshot in the background")
            if gate:
                export_sql("DROP TRIGGER e2e_vault_pause ON public.article; DROP FUNCTION public.e2e_vault_pause();")
            print("Scheduled publish and automatic vault import reached the public snapshot.")

        if os.environ.get("FSUSBLOG_E2E_SINGLE_PG_SLOT") == "1":
            # Reuse the same DB, authenticator and origin after a clean server stop.
            # Only these targeted mutations are exercised with the restricted pool.
            srv_proc.terminate()
            assert srv_proc.wait(timeout=5) == 0
            single_env = {**env, "FSUSBLOG_DB_POOL_SIZE": "1"}
            single_env.pop("FSUSBLOG_VAULT_DIR", None)
            srv_proc = subprocess.Popen(
                [str(BIN_DIR / "fsusblog-server"), "--host", "127.0.0.1", "--port", str(http_port)],
                env=single_env, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
            )
            assert "Listening on" in srv_proc.stdout.readline()
            warm = encode_aeds(240, b'{"action":"warm"}')
            st, _, _, _ = http_req(http_port, "POST", "/api/binary/author/cache/actions", warm, base_mut)
            assert st in (401, 403), "Single-slot cache administration must still reject anonymous users"
            audit_query = "SELECT count(*) FROM public.v1_audit_log WHERE action IN ('cache.action', 'integrity.fix')"
            audit_before = int(export_sql(audit_query))
            st, _, _, raw = http_req(http_port, "POST", "/api/binary/author/cache/actions", warm, auth_hdrs)
            assert st == 200 and json.loads(decode_aeds(raw)[1])["ok"] is True, f"Single-slot cache warm: {st}"
            st, _, _, raw = http_req(
                http_port, "POST", "/api/binary/author/integrity/fix", encode_aeds(240, b"{}"), auth_hdrs,
            )
            assert st == 200 and json.loads(decode_aeds(raw)[1])["healthy"] is True, f"Single-slot integrity: {st}"
            unique_title = "Single Connection Public Import"
            imported = encode_aeds(240, json.dumps({"title": unique_title, "body": "# Valid import", "published": True}).encode())
            st, _, _, raw = http_req(http_port, "POST", "/api/binary/author/articles/import", imported, auth_hdrs)
            assert st == 200, f"Single-slot public import: {st}"
            receipt = json.loads(decode_aeds(raw)[1])
            assert receipt["importedCount"] == 1
            import_id = receipt["articleIds"][0]
            st, _, _, raw = http_req(http_port, "GET", f"/api/binary/article/{import_id}.aeds")
            assert st == 200 and unique_title.encode() in decode_aeds(raw)[1], "Publication must be visible on the next read"
            assert int(export_sql(audit_query)) == audit_before + 2, "Cache warm and integrity repair remain audited"
            waf_audits = int(export_sql("SELECT count(*) FROM public.v1_audit_log WHERE action='waf.options.update'"))
            st, _, _, raw = http_req(
                http_port, "PUT", "/api/binary/admin/security/anti-crawler/options", encode_aeds(240, b"{}"), auth_hdrs,
            )
            assert st == 200 and json.loads(decode_aeds(raw)[1])["updated"] is True, f"Single-slot options audit: {st}"
            assert int(export_sql("SELECT count(*) FROM public.v1_audit_log WHERE action='waf.options.update'")) == waf_audits + 1
            print("Single-slot PostgreSQL HTTP: cache warm, integrity fix, published import and options audit passed.")

        if os.environ.get("FSUSBLOG_E2E_PUBLISH_CONTENTION") == "1":
            def admin_sql(sql: str) -> None:
                subprocess.run(
                    [str(PG_BIN / "psql"), "-h", str(tmpdir), "-p", str(pg_port), "-U", "postgres",
                     "-d", "fsusblog_v3", "-v", "ON_ERROR_STOP=1", "-c", sql],
                    env=pg_env, check=True, capture_output=True, text=True,
                )
            probe_publish_head_contention(http_port, auth_hdrs, export_sql, admin_sql)

        if os.environ.get("FSUSBLOG_E2E_SCHEDULED_HEAD_BATCH") == "1":
            def schedule_admin_sql(sql: str) -> str:
                return subprocess.run(
                    [str(PG_BIN / "psql"), "-h", str(tmpdir), "-p", str(pg_port), "-U", "postgres",
                     "-d", "fsusblog_v3", "-v", "ON_ERROR_STOP=1", "-tAc", sql],
                    env=pg_env, check=True, capture_output=True, text=True,
                ).stdout.strip()
            probe_scheduled_head_batch(http_port, auth_hdrs, export_sql, schedule_admin_sql, signing_key_path)
            schedule_psql = [
                str(PG_BIN / "psql"), "-h", str(tmpdir), "-p", str(pg_port), "-U", "postgres",
                "-d", "fsusblog_v3", "-v", "ON_ERROR_STOP=1",
            ]
            for before_head in (True, False):
                probe_scheduled_manual_interleave(
                    http_port, auth_hdrs, export_sql, schedule_admin_sql, schedule_psql, before_head=before_head,
                )

        if os.environ.get("FSUSBLOG_E2E_MIXED_ARRIVALS") == "1":
            benchmark_mixed_arrivals(http_port, origin, art_id, auth_hdrs, signing_key_path)

        # 18. V2.1.0 Default Favicon/PWA Shell + V3 Admin SPA Shells + Admin Direct Comment + Permanent Trash Purge
        st, _, _, home_html = http_req(http_port, "GET", "/")
        assert st == 200 and b"favicon.svg" in home_html and b"fsus-public-origin" not in home_html, "Home HTML V2.1.0 shell parity"
        st, _, _, ico_bytes = http_req(http_port, "GET", "/favicon.ico")
        assert st == 200 and len(ico_bytes) > 100, f"Default /favicon.ico missing: {st}"
        st, _, _, manifest_bytes = http_req(http_port, "GET", "/manifest.webmanifest")
        assert st == 200 and b"android-chrome-192x192.png" in manifest_bytes, f"Default PWA icons missing in manifest: {st} {manifest_bytes!r}"
        st, _, _, svg_bytes = http_req(http_port, "GET", "/assets/favicon/favicon.svg")
        assert st == 200 and b"<svg" in svg_bytes, f"Default /assets/favicon/favicon.svg missing: {st}"
        for admin_spa in ("/admin/shield", "/admin/ops"):
            st, spa_hdrs, _, spa_html = http_req(http_port, "GET", admin_spa)
            assert st == 200 and b"<!doctype html>" in spa_html.lower() and b'id="app"' in spa_html and "noindex" in spa_hdrs.get("x-robots-tag", ""), f"Admin SPA shell {admin_spa} failed: {st}"

        # Admin PoW-exempt direct public comment + official author badge
        pub_gen = int(export_sql(f"SELECT publication_id FROM public.article_publication WHERE article_id={art_id}"))
        st, elig_hdrs, _, _ = http_req(
            http_port, "GET", f"/api/v2/comments/eligibility/{art_id}.aeds?publication={pub_gen}",
            headers={"Cookie": cookie_header(admin_jar)},
        )
        assert st == 200 and elig_hdrs.get("x-fsus-comment-pow-exempt") == "1", f"Admin PoW exemption missing: {st} {elig_hdrs}"
        direct_body = encode_aeds(
            32792,
            struct.pack("<iq", art_id, pub_gen) + uuid.uuid4().bytes + b"\x01" + aeds_text("lyuao_v3") + aeds_text("Direct official admin note without PoW."),
        )
        st, _, _, raw = http_req(http_port, "POST", "/api/v2/comments/submit.aeds", direct_body, auth_hdrs)
        assert st == 200 and decode_aeds(raw)[0] == 32793, f"Admin direct comment submit failed: {st}"
        rcpt_pay = decode_aeds(raw)[1]
        assert rcpt_pay[12] == 1, f"Admin direct comment must publish immediately (status=1), got {rcpt_pay[12]}"
        st, _, _, raw = http_req(http_port, "GET", f"/api/binary/comment/{art_id}")
        assert st == 200 and b"author" in decode_aeds(raw)[1], "Official author badge missing in comment roots"

        # V2.1.0 Permanent Trash Purge (Availability -> Preview -> Step-Up -> Execute hard-delete)
        st, _, _, _ = http_req(http_port, "GET", "/api/v2/admin/identity/articles/trash/purge/available.aeds", headers=auth_hdrs)
        assert st == 204, f"Trash purge availability failed: {st}"
        td_title, td_body = aeds_text("Disposable Trash Purge Article"), aeds_text("Temporary body to purge.")
        td_draft = struct.pack("<iq", 0, 0) + uuid.uuid4().bytes + td_title + td_body
        st, _, _, raw = http_req(http_port, "POST", "/api/v2/authoring/save.aeds", encode_aeds(32771, td_draft), auth_hdrs)
        assert st == 200
        td_id, td_rev = struct.unpack_from("<iq", decode_aeds(raw)[1])
        td_del = struct.pack("<iq", td_id, td_rev) + uuid.uuid4().bytes + td_title + td_body
        st, _, _, _ = http_req(http_port, "POST", "/api/v2/authoring/delete.aeds", encode_aeds(32771, td_del), auth_hdrs)
        assert st == 200
        td_rev = int(export_sql(f"SELECT revision FROM public.article WHERE id={td_id}"))
        st, _, _, raw = http_req(
            http_port, "GET",
            f"/api/v2/admin/identity/articles/trash/purge/preview.aeds?articleId={td_id}&revision={td_rev}",
            headers=auth_hdrs,
        )
        assert st == 200 and decode_aeds(raw)[0] == 33082, f"Trash purge preview failed: {st}"
        purge_intent = encode_aeds(33083, struct.pack("<iqB", td_id, td_rev, 1) + uuid.uuid4().bytes)
        st, _, _, raw = http_req(http_port, "POST", "/api/v2/admin/identity/articles/trash/purge/step-up/begin.aeds", purge_intent, auth_hdrs)
        assert st == 200
        ps_state, _, ps_chall = decode_passkey_login_begin(raw)
        ps_assert = admin_key.make_assertion(ps_state, ps_chall, discoverable=False)
        st, _, _, raw = http_req(http_port, "POST", "/api/v2/admin/identity/articles/trash/purge/step-up/complete.aeds", ps_assert, auth_hdrs)
        assert st == 200
        ps_proof = decode_mfa_challenge_result_proof(raw)
        st, _, _, raw = http_req(
            http_port, "POST", "/api/v2/admin/identity/articles/trash/purge/execute.aeds", purge_intent,
            {**auth_hdrs, "X-Fsus-Mfa-Proof": ps_proof},
        )
        assert st == 200 and decode_aeds(raw)[0] == 33084, f"Trash purge execute failed: {st}"

        st, _, _, _ = http_req(http_port, "GET", "/api/v2/authoring/session.aeds", headers={"Cookie": cookie_header(admin_jar)})
        assert st == 200
        st, _, _, _ = http_req(http_port, "POST", "/api/v2/identity/sign-out.aeds", b"", {**base_mut, "Cookie": cookie_header(admin_jar)})
        assert st == 200
        st, _, _, _ = http_req(http_port, "GET", "/api/v2/authoring/session.aeds", headers={"Cookie": cookie_header(admin_jar)})
        assert st == 401, f"Revoked session must fail immediately, got {st}"

        print("PostgreSQL 18 + HTTP/1.1 + AEDS v2 + WebAuthn P-256 + Full V1/V2/V3 Fusion (Phases 1-7) E2E PASSED!")
        return 0
    finally:
        if srv_proc is not None and srv_proc.poll() is None:
            srv_proc.terminate()
            try:
                srv_proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                srv_proc.kill()
                srv_proc.wait(timeout=5)
        if pg_started:
            subprocess.run([str(PG_BIN / "pg_ctl"), "-D", str(pgdata), "-m", "immediate", "stop"], env=pg_env, capture_output=True)
        shutil.rmtree(tmpdir, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
