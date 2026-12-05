"""AEDS v2 wire frame codecs, PoW solver, and PNG fixture generator (stdlib only)."""
from __future__ import annotations

import base64
import hashlib
import struct
import zlib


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

    return state_tok, rd(0).decode("utf-8"), rd(4), rd(5)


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


def solve_pow_challenge(raw: bytes, client_nonce: str = "0123456789abcdef0123456789abcdef") -> str:
    ftype, pay = decode_aeds(raw)
    assert ftype == 30, f"Expected PowChallenge(30), got {ftype}"
    salt = pay[0:64].split(b"\x00", 1)[0].decode("ascii")
    diff = struct.unpack_from("<i", pay, 64)[0]
    ts_ms = struct.unpack_from("<q", pay, 68)[0]
    sig = pay[76:204].split(b"\x00", 1)[0].decode("ascii")
    full_bytes, rem_bits = divmod(diff, 8)
    mask = (0xFF << (8 - rem_bits)) & 0xFF
    nonce_i = 0
    while True:
        nonce = str(nonce_i)
        d = hashlib.sha384(f"{salt}:{nonce}:{client_nonce}".encode("utf-8")).digest()
        if all(d[j] == 0 for j in range(full_bytes)) and (rem_bits == 0 or (d[full_bytes] & mask) == 0):
            break
        nonce_i += 1

    def u16_str(s: str) -> bytes:
        b = s.encode("utf-8")
        return struct.pack("<H", len(b)) + b

    proof_raw = (
        b"FPOW\x01"
        + struct.pack("<iq", diff, ts_ms)
        + u16_str(salt)
        + u16_str(nonce)
        + u16_str(sig)
        + u16_str(client_nonce)
    )
    return base64.b64encode(proof_raw).decode("ascii")


def make_tiny_png(color: tuple[int, int, int, int] = (0x10, 0x20, 0x30, 0xFF)) -> bytes:
    def chunk(tag: bytes, body: bytes) -> bytes:
        return struct.pack(">I", len(body)) + tag + body + struct.pack(">I", zlib.crc32(tag + body) & 0xFFFFFFFF)

    ihdr = struct.pack(">IIBBBBB", 2, 2, 8, 6, 0, 0, 0)
    raw_rows = (b"\x00" + bytes(color) * 2) * 2
    return b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", ihdr) + chunk(b"IDAT", zlib.compress(raw_rows)) + chunk(b"IEND", b"")
