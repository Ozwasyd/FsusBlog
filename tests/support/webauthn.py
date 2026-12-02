"""Pure-Python NIST P-256 + DER + CBOR WebAuthn software authenticator (stdlib only)."""
from __future__ import annotations

import base64
import hashlib
import json
import secrets
import struct

from .aeds_client import encode_passkey_login_complete, encode_passkey_register_complete

P256_P = 0xFFFFFFFF00000001000000000000000000000000FFFFFFFFFFFFFFFFFFFFFFFF
P256_A = P256_P - 3
P256_N = 0xFFFFFFFF00000000FFFFFFFFFFFFFFFFBCE6FAADA7179E84F3B9CAC2FC632551
P256_GX = 0x6B17D1F2E12C4247F8BCE6E563A440F277037D812DEB33A0F4A13945D898C296
P256_GY = 0x4FE342E2FE1A7F9B8EE7EB4A7C0F9E162BCE33576B315ECECBB6406837BF51F5


def p256_add(p1: tuple[int, int] | None, p2: tuple[int, int] | None) -> tuple[int, int] | None:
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


def p256_mul(k: int, pt: tuple[int, int] = (P256_GX, P256_GY)) -> tuple[int, int]:
    res = None
    addend: tuple[int, int] | None = pt
    while k > 0:
        if k & 1:
            res = p256_add(res, addend)
        addend = p256_add(addend, addend)
        k >>= 1
    assert res is not None
    return res


def _der_int(v: int) -> bytes:
    b = v.to_bytes((v.bit_length() + 7) // 8 or 1, "big")
    if b[0] & 0x80:
        b = b"\x00" + b
    return bytes([0x02, len(b)]) + b


def p256_sign_der(priv: int, msg: bytes) -> bytes:
    z = int.from_bytes(hashlib.sha256(msg).digest(), "big") % P256_N
    while True:
        k = secrets.randbelow(P256_N - 1) + 1
        rx, _ = p256_mul(k)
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


def p256_verify_raw_hex(public_point: tuple[int, int], msg: bytes, hex_sig: str) -> bool:
    if not isinstance(hex_sig, str) or len(hex_sig) != 128:
        return False
    r, s = int(hex_sig[:64], 16), int(hex_sig[64:], 16)
    if not (0 < r < P256_N and 0 < s <= P256_N // 2):
        return False
    w = pow(s, -1, P256_N)
    z = int.from_bytes(hashlib.sha256(msg).digest(), "big")
    xy = p256_add(p256_mul((z * w) % P256_N), p256_mul((r * w) % P256_N, public_point))
    return xy is not None and (xy[0] % P256_N) == r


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
        self.pub_x, self.pub_y = p256_mul(self.priv)
        self.cred_id = secrets.token_bytes(32)
        self.user_handle: bytes = b""
        self.sign_count = 0

    def cose_public_key(self) -> bytes:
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
        return encode_passkey_register_complete(
            state_token, b64u(self.cred_id).encode("ascii"), self.cred_id, client_data, att_obj
        )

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
        sig = p256_sign_der(self.priv, auth_data + hashlib.sha256(client_data).digest())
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
