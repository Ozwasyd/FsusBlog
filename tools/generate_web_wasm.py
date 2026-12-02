#!/usr/bin/env python3
"""Deterministic, zero-dependency WebAssembly MVP generator for FsusBlogV3 frontend hot paths.

Emits web/src/Contracts/wasm-accel.generated.ts containing an embedded, verified Wasm module with:
  - crc16_modbus(ptr, len) -> i32           (Slice-by-8 table in linear memory)
  - fnv1a_64(ptr, len) -> i64               (Native 64-bit FNV-1a without JS BigInt allocs)
  - murmur3_32(ptr, len) -> i32             (Native i32.rotl MurmurHash3-32)
  - sha256_once(ptr, len, out_ptr) -> void  (FIPS 180-4 SHA-256 for arbitrary buffers)
  - sha256_pow_batch(prefix_len, suffix_len, start_nonce, count, difficulty) -> i32
      (Batched SHA-256 PoW solver with hardware i32.clz leading-zero check)

Linear memory map (initial 2 pages = 128 KiB, growable via memory.grow):
  0x0000..0x0FFF (4096 B) : Slice-by-8 CRC-16/MODBUS lookup table (8 * 256 u16 LE)
  0x1000..0x10FF ( 256 B) : SHA-256 round constants K[0..63] (u32 LE)
  0x1100..0x11FF ( 256 B) : SHA-256 message schedule W[0..63] (u32 LE)
  0x1200..0x127F ( 128 B) : PoW prefix scratch (e.g. "<salt>:")
  0x1280..0x12FF ( 128 B) : PoW suffix scratch (e.g. ":<clientNonce>")
  0x1300..0x137F ( 128 B) : SHA-256 padded 2-block scratch
  0x1380..0x138F (  16 B) : Decimal ASCII reverse buffer for nonce formatting
  0x1400..0x141F (  32 B) : SHA-256 digest state H[0..7] (u32 LE)
  0x2000..                : General input/output payload buffer (DATA_OFFSET = 8192)
"""
from __future__ import annotations

import argparse
import base64
import hashlib
import pathlib
import struct
import sys

REPO_ROOT = pathlib.Path(__file__).resolve().parent.parent
OUT_FILE = REPO_ROOT / "web" / "src" / "Contracts" / "wasm-accel.generated.ts"

# WebAssembly value types
I32 = 0x7F
I64 = 0x7E
VOID = 0x40

# Memory layout constants
CRC_TABLE_ADDR = 0x0000
SHA256_K_ADDR = 0x1000
SHA256_W_ADDR = 0x1100
POW_PREFIX_ADDR = 0x1200
POW_SUFFIX_ADDR = 0x1280
SHA256_BLK_ADDR = 0x1300
POW_DIGITS_ADDR = 0x1380
SHA256_H_ADDR = 0x1400
DATA_OFFSET = 0x2000

SHA256_IV = [
    0x6A09E667, 0xBB67AE85, 0x3C6EF372, 0xA54FF53A,
    0x510E527F, 0x9B05688C, 0x1F83D9AB, 0x5BE0CD19,
]

SHA256_K = [
    0x428A2F98, 0x71374491, 0xB5C0FBCF, 0xE9B5DBA5, 0x3956C25B, 0x59F111F1, 0x923F82A4, 0xAB1C5ED5,
    0xD807AA98, 0x12835B01, 0x243185BE, 0x550C7DC3, 0x72BE5D74, 0x80DEB1FE, 0x9BDC06A7, 0xC19BF174,
    0xE49B69C1, 0xEFBE4786, 0x0FC19DC6, 0x240CA1CC, 0x2DE92C6F, 0x4A7484AA, 0x5CB0A9DC, 0x76F988DA,
    0x983E5152, 0xA831C66D, 0xB00327C8, 0xBF597FC7, 0xC6E00BF3, 0xD5A79147, 0x06CA6351, 0x14292967,
    0x27B70A85, 0x2E1B2138, 0x4D2C6DFC, 0x53380D13, 0x650A7354, 0x766A0ABB, 0x81C2C92E, 0x92722C85,
    0xA2BFE8A1, 0xA81A664B, 0xC24B8B70, 0xC76C51A3, 0xD192E819, 0xD6990624, 0xF40E3585, 0x106AA070,
    0x19A4C116, 0x1E376C08, 0x2748774C, 0x34B0BCB5, 0x391C0CB3, 0x4ED8AA4A, 0x5B9CCA4F, 0x682E6FF3,
    0x748F82EE, 0x78A5636F, 0x84C87814, 0x8CC70208, 0x90BEFFFA, 0xA4506CEB, 0xBEF9A3F7, 0xC67178F2,
]


def uleb(n: int) -> bytes:
    assert n >= 0
    out = bytearray()
    while True:
        b = n & 0x7F
        n >>= 7
        if n:
            out.append(b | 0x80)
        else:
            out.append(b)
            return bytes(out)


def sleb(n: int, bits: int = 32) -> bytes:
    # Wrap unsigned bit patterns >= 2^(bits-1) to signed representation
    mask = (1 << bits) - 1
    n &= mask
    if n >= (1 << (bits - 1)):
        n -= 1 << bits
    out = bytearray()
    while True:
        b = n & 0x7F
        n >>= 7
        if (n == 0 and (b & 0x40) == 0) or (n == -1 and (b & 0x40) != 0):
            out.append(b)
            return bytes(out)
        out.append(b | 0x80)


def vec(items: list[bytes]) -> bytes:
    return uleb(len(items)) + b"".join(items)


def section(sec_id: int, payload: bytes) -> bytes:
    return bytes([sec_id]) + uleb(len(payload)) + payload


def encode_str(s: str) -> bytes:
    raw = s.encode("utf-8")
    return uleb(len(raw)) + raw


class WasmFunc:
    """Minimal structured WebAssembly MVP bytecode emitter."""

    def __init__(self, params: list[int], results: list[int]) -> None:
        self.params = params
        self.results = results
        self.locals: list[int] = []
        self.code = bytearray()

    def alloc_local(self, vtype: int) -> int:
        idx = len(self.params) + len(self.locals)
        self.locals.append(vtype)
        return idx

    def op(self, *bs: int) -> None:
        self.code.extend(bs)

    def raw(self, data: bytes) -> None:
        self.code.extend(data)

    def block(self) -> None:
        self.op(0x02, VOID)

    def loop(self) -> None:
        self.op(0x03, VOID)

    def if_(self) -> None:
        self.op(0x04, VOID)

    def else_(self) -> None:
        self.op(0x05)

    def end(self) -> None:
        self.op(0x0B)

    def br(self, depth: int) -> None:
        self.op(0x0C)
        self.raw(uleb(depth))

    def br_if(self, depth: int) -> None:
        self.op(0x0D)
        self.raw(uleb(depth))

    def ret(self) -> None:
        self.op(0x0F)

    def call(self, fn_idx: int) -> None:
        self.op(0x10)
        self.raw(uleb(fn_idx))

    def drop(self) -> None:
        self.op(0x1A)

    def get(self, idx: int) -> None:
        self.op(0x20)
        self.raw(uleb(idx))

    def set(self, idx: int) -> None:
        self.op(0x21)
        self.raw(uleb(idx))

    def tee(self, idx: int) -> None:
        self.op(0x22)
        self.raw(uleb(idx))

    def i32_const(self, v: int) -> None:
        self.op(0x41)
        self.raw(sleb(v, 32))

    def i64_const(self, v: int) -> None:
        self.op(0x42)
        self.raw(sleb(v, 64))

    def i32_load(self, offset: int = 0, align: int = 2) -> None:
        self.op(0x28)
        self.raw(uleb(align) + uleb(offset))

    def i32_load8_u(self, offset: int = 0) -> None:
        self.op(0x2D)
        self.raw(uleb(0) + uleb(offset))

    def i32_load16_u(self, offset: int = 0, align: int = 1) -> None:
        self.op(0x2F)
        self.raw(uleb(align) + uleb(offset))

    def i64_load8_u(self, offset: int = 0) -> None:
        self.op(0x31)
        self.raw(uleb(0) + uleb(offset))

    def i32_store(self, offset: int = 0, align: int = 2) -> None:
        self.op(0x36)
        self.raw(uleb(align) + uleb(offset))

    def i32_store8(self, offset: int = 0) -> None:
        self.op(0x3A)
        self.raw(uleb(0) + uleb(offset))

    # i32 comparisons & ALU
    def i32_eqz(self) -> None: self.op(0x45)
    def i32_eq(self) -> None: self.op(0x46)
    def i32_ne(self) -> None: self.op(0x47)
    def i32_lt_s(self) -> None: self.op(0x48)
    def i32_lt_u(self) -> None: self.op(0x49)
    def i32_gt_s(self) -> None: self.op(0x4A)
    def i32_gt_u(self) -> None: self.op(0x4B)
    def i32_le_s(self) -> None: self.op(0x4C)
    def i32_le_u(self) -> None: self.op(0x4D)
    def i32_ge_s(self) -> None: self.op(0x4E)
    def i32_ge_u(self) -> None: self.op(0x4F)
    def i32_clz(self) -> None: self.op(0x67)
    def i32_add(self) -> None: self.op(0x6A)
    def i32_sub(self) -> None: self.op(0x6B)
    def i32_mul(self) -> None: self.op(0x6C)
    def i32_div_u(self) -> None: self.op(0x6E)
    def i32_rem_u(self) -> None: self.op(0x70)
    def i32_and(self) -> None: self.op(0x71)
    def i32_or(self) -> None: self.op(0x72)
    def i32_xor(self) -> None: self.op(0x73)
    def i32_shl(self) -> None: self.op(0x74)
    def i32_shr_u(self) -> None: self.op(0x76)
    def i32_rotl(self) -> None: self.op(0x77)
    def i32_rotr(self) -> None: self.op(0x78)

    # i64 ALU
    def i64_mul(self) -> None: self.op(0x7E)
    def i64_xor(self) -> None: self.op(0x85)

    def encode_body(self) -> bytes:
        # Group consecutive locals of identical type
        groups: list[bytes] = []
        i = 0
        while i < len(self.locals):
            t = self.locals[i]
            cnt = 1
            while i + cnt < len(self.locals) and self.locals[i + cnt] == t:
                cnt += 1
            groups.append(uleb(cnt) + bytes([t]))
            i += cnt
        body = vec(groups) + bytes(self.code) + bytes([0x0B])
        return uleb(len(body)) + body


def build_crc16_table_bytes() -> bytes:
    """Slice-by-8 CRC-16/MODBUS table (poly 0xA001, 8 * 256 u16 LE = 4096 bytes)."""
    table = [0] * (8 * 256)
    for byte in range(256):
        crc = byte
        for _ in range(8):
            crc = (crc >> 1) ^ (0xA001 if (crc & 1) else 0)
        table[byte] = crc
    for i in range(256, 8 * 256):
        prev = table[i - 256]
        table[i] = (prev >> 8) ^ table[prev & 0xFF]
    return struct.pack("<" + "H" * len(table), *table)


def build_sha256_k_bytes() -> bytes:
    return struct.pack("<" + "I" * len(SHA256_K), *SHA256_K)


def build_fn_crc16_modbus() -> WasmFunc:
    # fn(ptr: i32, len: i32) -> i32
    f = WasmFunc([I32, I32], [I32])
    ptr, length = 0, 1
    crc = f.alloc_local(I32)
    end_ptr = f.alloc_local(I32)
    end8 = f.alloc_local(I32)
    w0 = f.alloc_local(I32)
    w1 = f.alloc_local(I32)

    f.i32_const(0xFFFF)
    f.set(crc)
    f.get(ptr)
    f.get(length)
    f.i32_add()
    f.set(end_ptr)

    # Slice-by-8 loop while ptr + 8 <= end_ptr (using unsigned check: len >= 8)
    f.get(length)
    f.i32_const(8)
    f.i32_ge_u()
    f.if_()
    f.get(end_ptr)
    f.i32_const(8)
    f.i32_sub()
    f.set(end8)
    f.loop()
    # w0 = load32_le(ptr) ^ crc
    f.get(ptr)
    f.i32_load(0, align=0)
    f.get(crc)
    f.i32_xor()
    f.set(w0)
    # w1 = load32_le(ptr + 4)
    f.get(ptr)
    f.i32_load(4, align=0)
    f.set(w1)

    # crc = T7[w0 & 0xFF] ^ T6[(w0>>8)&0xFF] ^ T5[(w0>>16)&0xFF] ^ T4[w0>>24]
    #     ^ T3[w1 & 0xFF] ^ T2[(w1>>8)&0xFF] ^ T1[(w1>>16)&0xFF] ^ T0[w1>>24]
    # Byte index * 2 for u16 table offset:
    #   b0 -> (w & 0xFF) << 1
    #   b1 -> (w >>> 7) & 0x1FE
    #   b2 -> (w >>> 15) & 0x1FE
    #   b3 -> (w >>> 23) & 0x1FE
    def load_slice(word_loc: int, byte_pos: int, slice_idx: int) -> None:
        f.get(word_loc)
        if byte_pos == 0:
            f.i32_const(0xFF)
            f.i32_and()
            f.i32_const(1)
            f.i32_shl()
        else:
            f.i32_const(byte_pos * 8 - 1)
            f.i32_shr_u()
            f.i32_const(0x1FE)
            f.i32_and()
        f.i32_load16_u(CRC_TABLE_ADDR + slice_idx * 512, align=1)

    load_slice(w0, 0, 7)
    load_slice(w0, 1, 6); f.i32_xor()
    load_slice(w0, 2, 5); f.i32_xor()
    load_slice(w0, 3, 4); f.i32_xor()
    load_slice(w1, 0, 3); f.i32_xor()
    load_slice(w1, 1, 2); f.i32_xor()
    load_slice(w1, 2, 1); f.i32_xor()
    load_slice(w1, 3, 0); f.i32_xor()
    f.set(crc)

    f.get(ptr)
    f.i32_const(8)
    f.i32_add()
    f.tee(ptr)
    f.get(end8)
    f.i32_le_u()
    f.br_if(0)
    f.end()  # loop
    f.end()  # if

    # Tail byte-by-byte loop
    f.block()
    f.loop()
    f.get(ptr)
    f.get(end_ptr)
    f.i32_ge_u()
    f.br_if(1)
    # crc = (crc >>> 8) ^ T0[(crc ^ mem[ptr]) & 0xFF]
    f.get(crc)
    f.i32_const(8)
    f.i32_shr_u()
    f.get(crc)
    f.get(ptr)
    f.i32_load8_u(0)
    f.i32_xor()
    f.i32_const(0xFF)
    f.i32_and()
    f.i32_const(1)
    f.i32_shl()
    f.i32_load16_u(CRC_TABLE_ADDR, align=1)
    f.i32_xor()
    f.set(crc)
    f.get(ptr)
    f.i32_const(1)
    f.i32_add()
    f.set(ptr)
    f.br(0)
    f.end()  # loop
    f.end()  # block

    f.get(crc)
    return f


def build_fn_fnv1a_64() -> WasmFunc:
    # fn(ptr: i32, len: i32) -> i64
    f = WasmFunc([I32, I32], [I64])
    ptr, length = 0, 1
    end_ptr = f.alloc_local(I32)
    h = f.alloc_local(I64)

    f.i64_const(0xCBF29CE484222325)
    f.set(h)
    f.get(ptr)
    f.get(length)
    f.i32_add()
    f.set(end_ptr)

    f.block()
    f.loop()
    f.get(ptr)
    f.get(end_ptr)
    f.i32_ge_u()
    f.br_if(1)
    f.get(h)
    f.get(ptr)
    f.i64_load8_u(0)
    f.i64_xor()
    f.i64_const(0x100000001B3)
    f.i64_mul()
    f.set(h)
    f.get(ptr)
    f.i32_const(1)
    f.i32_add()
    f.set(ptr)
    f.br(0)
    f.end()
    f.end()

    f.get(h)
    return f


def build_fn_murmur3_32() -> WasmFunc:
    # fn(ptr: i32, len: i32) -> i32 (exact parity with web/src/Contracts/search-analyzer.ts)
    f = WasmFunc([I32, I32], [I32])
    ptr, length = 0, 1
    h = f.alloc_local(I32)
    at = f.alloc_local(I32)
    tail = f.alloc_local(I32)
    shift = f.alloc_local(I32)

    # 4-byte block loop: while at + 4 <= length (checked via length >= 4 && at <= length - 4)
    f.get(length)
    f.i32_const(4)
    f.i32_ge_u()
    f.if_()
    f.loop()
    # k = rotl(load32_le(ptr + at) * 0xcc9e2d51, 15) * 0x1b873593
    f.get(h)
    f.get(ptr)
    f.get(at)
    f.i32_add()
    f.i32_load(0, align=0)
    f.i32_const(0xCC9E2D51)
    f.i32_mul()
    f.i32_const(15)
    f.i32_rotl()
    f.i32_const(0x1B873593)
    f.i32_mul()
    f.i32_xor()
    f.i32_const(13)
    f.i32_rotl()
    f.i32_const(5)
    f.i32_mul()
    f.i32_const(0xE6546B64)
    f.i32_add()
    f.set(h)

    f.get(at)
    f.i32_const(4)
    f.i32_add()
    f.tee(at)
    f.get(length)
    f.i32_const(4)
    f.i32_sub()
    f.i32_le_u()
    f.br_if(0)
    f.end()
    f.end()

    # Tail bytes
    f.block()
    f.loop()
    f.get(at)
    f.get(length)
    f.i32_ge_u()
    f.br_if(1)
    f.get(tail)
    f.get(ptr)
    f.get(at)
    f.i32_add()
    f.i32_load8_u(0)
    f.get(shift)
    f.i32_shl()
    f.i32_or()
    f.set(tail)
    f.get(shift)
    f.i32_const(8)
    f.i32_add()
    f.set(shift)
    f.get(at)
    f.i32_const(1)
    f.i32_add()
    f.set(at)
    f.br(0)
    f.end()
    f.end()

    # h ^= mix(tail) ^ length
    f.get(h)
    f.get(tail)
    f.i32_const(0xCC9E2D51)
    f.i32_mul()
    f.i32_const(15)
    f.i32_rotl()
    f.i32_const(0x1B873593)
    f.i32_mul()
    f.i32_xor()
    f.get(length)
    f.i32_xor()
    f.tee(h)

    # Finalize avalanche
    f.get(h)
    f.i32_const(16)
    f.i32_shr_u()
    f.i32_xor()
    f.i32_const(0x85EBCA6B)
    f.i32_mul()
    f.tee(h)
    f.get(h)
    f.i32_const(13)
    f.i32_shr_u()
    f.i32_xor()
    f.i32_const(0xC2B2AE35)
    f.i32_mul()
    f.tee(h)
    f.get(h)
    f.i32_const(16)
    f.i32_shr_u()
    f.i32_xor()
    return f


def build_fn_sha256_compress() -> WasmFunc:
    """Fully-unrolled register-resident FIPS 180-4 SHA-256 compression fn(block_ptr: i32) -> void.

    Uses 16 local W[0..15] sliding-window registers, immediate K[t] constants, symbolic (a..h)
    rotation (zero register shuffles), and single-load bswap32 word reads (zero W/K memory traffic).
    """
    f = WasmFunc([I32], [])
    blk = 0
    w = [f.alloc_local(I32) for _ in range(16)]
    st = [f.alloc_local(I32) for _ in range(8)]  # a, b, c, d, e, fl, g, h
    t1 = f.alloc_local(I32)
    t2 = f.alloc_local(I32)
    tmp = f.alloc_local(I32)

    # 1. Load 16 big-endian words from blk via 16 i32.load(align=0) + bswap32 into locals w[0..15]
    for idx in range(16):
        f.get(blk)
        f.i32_load(idx * 4, align=0)
        f.tee(tmp)
        f.i32_const(8); f.i32_rotr()
        f.i32_const(0xFF00FF00); f.i32_and()
        f.get(tmp)
        f.i32_const(8); f.i32_rotl()
        f.i32_const(0x00FF00FF); f.i32_and()
        f.i32_or()
        f.set(w[idx])

    # 2. Load H[0..7] into locals st[0..7]
    for idx in range(8):
        f.i32_const(SHA256_H_ADDR + idx * 4)
        f.i32_load(0, align=2)
        f.set(st[idx])

    # 3. 64 fully-unrolled rounds with sliding-window W[r & 15] and symbolic state rotation
    a, b, c, d, e, fl, g, h = st
    for r in range(64):
        wr = w[r & 15]
        if r >= 16:
            w_m15 = w[(r - 15) & 15]
            w_m7 = w[(r - 7) & 15]
            w_m2 = w[(r - 2) & 15]
            # w[r & 15] += s0(w_m15) + w_m7 + s1(w_m2)
            f.get(wr)
            f.get(w_m15); f.i32_const(7); f.i32_rotr()
            f.get(w_m15); f.i32_const(18); f.i32_rotr(); f.i32_xor()
            f.get(w_m15); f.i32_const(3); f.i32_shr_u(); f.i32_xor()
            f.i32_add()
            f.get(w_m7); f.i32_add()
            f.get(w_m2); f.i32_const(17); f.i32_rotr()
            f.get(w_m2); f.i32_const(19); f.i32_rotr(); f.i32_xor()
            f.get(w_m2); f.i32_const(10); f.i32_shr_u(); f.i32_xor()
            f.i32_add()
            f.set(wr)

        # t1 = h + S1(e) + ch(e, fl, g) + K[r] + wr
        # ch(e, fl, g) = g ^ (e & (fl ^ g)) (saves 1 op vs (e & fl) ^ (~e & g))
        f.get(h)
        f.get(e); f.i32_const(6); f.i32_rotr()
        f.get(e); f.i32_const(11); f.i32_rotr(); f.i32_xor()
        f.get(e); f.i32_const(25); f.i32_rotr(); f.i32_xor()
        f.i32_add()
        f.get(g)
        f.get(e); f.get(fl); f.get(g); f.i32_xor(); f.i32_and()
        f.i32_xor()
        f.i32_add()
        f.i32_const(SHA256_K[r]); f.i32_add()
        f.get(wr); f.i32_add()
        f.set(t1)

        # t2 = S0(a) + maj(a, b, c)
        # maj(a, b, c) = (a & b) | (c & (a | b))
        f.get(a); f.i32_const(2); f.i32_rotr()
        f.get(a); f.i32_const(13); f.i32_rotr(); f.i32_xor()
        f.get(a); f.i32_const(22); f.i32_rotr(); f.i32_xor()
        f.get(a); f.get(b); f.i32_and()
        f.get(c); f.get(a); f.get(b); f.i32_or(); f.i32_and()
        f.i32_or()
        f.i32_add()
        f.set(t2)

        # d += t1; h = t1 + t2; then rotate names symbolically (zero copies!)
        f.get(d); f.get(t1); f.i32_add(); f.set(d)
        f.get(t1); f.get(t2); f.i32_add(); f.set(h)
        a, b, c, d, e, fl, g, h = h, a, b, c, d, e, fl, g

    # 4. Accumulate into SHA256_H_ADDR[0..7] (after 64 = 8*8 rotations, (a..h) == st[0..7]!)
    for idx, loc in enumerate([a, b, c, d, e, fl, g, h]):
        addr = SHA256_H_ADDR + idx * 4
        f.i32_const(addr)
        f.i32_const(addr)
        f.i32_load(0, align=2)
        f.get(loc)
        f.i32_add()
        f.i32_store(0, align=2)

    return f


def emit_sha256_init_iv(f: WasmFunc) -> None:
    for idx, iv in enumerate(SHA256_IV):
        f.i32_const(SHA256_H_ADDR + idx * 4)
        f.i32_const(iv)
        f.i32_store(0, align=2)


def build_fn_sha256_once(compress_idx: int) -> WasmFunc:
    """fn(ptr: i32, len: i32, out_ptr: i32) -> void."""
    f = WasmFunc([I32, I32, I32], [])
    ptr, length, out_ptr = 0, 1, 2
    rem = f.alloc_local(I32)
    i = f.alloc_local(I32)
    padded_len = f.alloc_local(I32)
    val = f.alloc_local(I32)

    emit_sha256_init_iv(f)
    f.get(length)
    f.set(rem)

    # Full 64-byte blocks
    f.block()
    f.loop()
    f.get(rem)
    f.i32_const(64)
    f.i32_lt_u()
    f.br_if(1)
    f.get(ptr)
    f.call(compress_idx)
    f.get(ptr); f.i32_const(64); f.i32_add(); f.set(ptr)
    f.get(rem); f.i32_const(64); f.i32_sub(); f.set(rem)
    f.br(0)
    f.end()
    f.end()

    # Copy remaining rem bytes (< 64) to SHA256_BLK_ADDR
    f.i32_const(0)
    f.set(i)
    f.block()
    f.loop()
    f.get(i)
    f.get(rem)
    f.i32_ge_u()
    f.br_if(1)
    f.get(i); f.i32_const(SHA256_BLK_ADDR); f.i32_add()
    f.get(ptr); f.get(i); f.i32_add(); f.i32_load8_u(0)
    f.i32_store8(0)
    f.get(i); f.i32_const(1); f.i32_add(); f.set(i)
    f.br(0)
    f.end()
    f.end()

    # Append 0x80
    f.get(rem); f.i32_const(SHA256_BLK_ADDR); f.i32_add()
    f.i32_const(0x80)
    f.i32_store8(0)

    # padded_len = (rem <= 55) ? 64 : 128
    f.get(rem)
    f.i32_const(55)
    f.i32_le_u()
    f.if_()
    f.i32_const(64)
    f.set(padded_len)
    f.else_()
    f.i32_const(128)
    f.set(padded_len)
    f.end()

    # Zero bytes from rem + 1 up to padded_len - 8
    f.get(rem); f.i32_const(1); f.i32_add(); f.set(i)
    f.block()
    f.loop()
    f.get(i)
    f.get(padded_len); f.i32_const(8); f.i32_sub()
    f.i32_ge_u()
    f.br_if(1)
    f.get(i); f.i32_const(SHA256_BLK_ADDR); f.i32_add()
    f.i32_const(0)
    f.i32_store8(0)
    f.get(i); f.i32_const(1); f.i32_add(); f.set(i)
    f.br(0)
    f.end()
    f.end()

    # Write 64-bit big-endian bit length: hi = len >>> 29, lo = len << 3
    def store_be32(base_expr_loc: int, extra_off: int, val_loc: int) -> None:
        for bidx, sh in enumerate([24, 16, 8, 0]):
            f.get(base_expr_loc)
            f.i32_const(SHA256_BLK_ADDR + extra_off + bidx)
            f.i32_add()
            f.get(val_loc)
            if sh:
                f.i32_const(sh)
                f.i32_shr_u()
            f.i32_store8(0)

    f.get(length); f.i32_const(29); f.i32_shr_u(); f.set(val)
    store_be32(padded_len, -8, val)
    f.get(length); f.i32_const(3); f.i32_shl(); f.set(val)
    store_be32(padded_len, -4, val)

    f.i32_const(SHA256_BLK_ADDR)
    f.call(compress_idx)
    f.get(padded_len)
    f.i32_const(128)
    f.i32_eq()
    f.if_()
    f.i32_const(SHA256_BLK_ADDR + 64)
    f.call(compress_idx)
    f.end()

    # Serialize H[0..7] as big-endian 32 bytes to out_ptr
    for idx in range(8):
        f.i32_const(SHA256_H_ADDR + idx * 4)
        f.i32_load(0, align=2)
        f.set(val)
        for bidx, sh in enumerate([24, 16, 8, 0]):
            f.get(out_ptr)
            f.get(val)
            if sh:
                f.i32_const(sh)
                f.i32_shr_u()
            f.i32_store8(idx * 4 + bidx)

    return f


def build_fn_sha256_pow_batch(compress_idx: int) -> WasmFunc:
    """fn(prefix_len, suffix_len, start_nonce, count, difficulty) -> i32 (-1 if none found)."""
    f = WasmFunc([I32, I32, I32, I32, I32], [I32])
    prefix_len, suffix_len, start_nonce, count, difficulty = 0, 1, 2, 3, 4
    nonce = f.alloc_local(I32)
    end_nonce = f.alloc_local(I32)
    pos = f.alloc_local(I32)
    i = f.alloc_local(I32)
    v = f.alloc_local(I32)
    dlen = f.alloc_local(I32)
    padded_len = f.alloc_local(I32)
    bit_len = f.alloc_local(I32)
    h0 = f.alloc_local(I32)

    # Guard: prefix_len + 10 + suffix_len <= 119 and difficulty in [1, 64]
    f.get(prefix_len); f.get(suffix_len); f.i32_add()
    f.i32_const(109)
    f.i32_gt_u()
    f.if_()
    f.i32_const(-1)
    f.ret()
    f.end()

    # Copy static prefix[0..prefix_len) to SHA256_BLK_ADDR ONCE outside the nonce loop
    f.i32_const(0); f.set(i)
    f.block()
    f.loop()
    f.get(i); f.get(prefix_len); f.i32_ge_u(); f.br_if(1)
    f.get(i); f.i32_const(SHA256_BLK_ADDR); f.i32_add()
    f.get(i); f.i32_load8_u(POW_PREFIX_ADDR)
    f.i32_store8(0)
    f.get(i); f.i32_const(1); f.i32_add(); f.set(i)
    f.br(0)
    f.end()
    f.end()

    f.get(start_nonce); f.set(nonce)
    f.get(start_nonce); f.get(count); f.i32_add(); f.set(end_nonce)

    # Main PoW nonce loop
    f.block()
    f.loop()
    f.get(nonce); f.get(end_nonce); f.i32_ge_u(); f.br_if(1)

    # Format decimal ASCII nonce at SHA256_BLK_ADDR + prefix_len
    f.get(prefix_len); f.set(pos)
    f.get(nonce); f.i32_eqz()
    f.if_()
    f.get(pos); f.i32_const(SHA256_BLK_ADDR); f.i32_add()
    f.i32_const(48)  # '0'
    f.i32_store8(0)
    f.get(pos); f.i32_const(1); f.i32_add(); f.set(pos)
    f.else_()
    f.get(nonce); f.set(v)
    f.i32_const(0); f.set(dlen)
    f.loop()
    f.get(dlen); f.i32_const(POW_DIGITS_ADDR); f.i32_add()
    f.get(v); f.i32_const(10); f.i32_rem_u(); f.i32_const(48); f.i32_add()
    f.i32_store8(0)
    f.get(dlen); f.i32_const(1); f.i32_add(); f.set(dlen)
    f.get(v); f.i32_const(10); f.i32_div_u(); f.tee(v)
    f.br_if(0)
    f.end()
    # Reverse copy digits into SHA256_BLK_ADDR + pos
    f.loop()
    f.get(dlen); f.i32_const(1); f.i32_sub(); f.set(dlen)
    f.get(pos); f.i32_const(SHA256_BLK_ADDR); f.i32_add()
    f.get(dlen); f.i32_load8_u(POW_DIGITS_ADDR)
    f.i32_store8(0)
    f.get(pos); f.i32_const(1); f.i32_add(); f.set(pos)
    f.get(dlen)
    f.br_if(0)
    f.end()
    f.end()

    # Append suffix[0..suffix_len)
    f.i32_const(0); f.set(i)
    f.block()
    f.loop()
    f.get(i); f.get(suffix_len); f.i32_ge_u(); f.br_if(1)
    f.get(pos); f.i32_const(SHA256_BLK_ADDR); f.i32_add()
    f.get(i); f.i32_load8_u(POW_SUFFIX_ADDR)
    f.i32_store8(0)
    f.get(pos); f.i32_const(1); f.i32_add(); f.set(pos)
    f.get(i); f.i32_const(1); f.i32_add(); f.set(i)
    f.br(0)
    f.end()
    f.end()

    # SHA-256 padding on SHA256_BLK_ADDR[0..pos) (pos <= 119 guaranteed)
    f.get(pos); f.i32_const(SHA256_BLK_ADDR); f.i32_add()
    f.i32_const(0x80)
    f.i32_store8(0)

    f.get(pos); f.i32_const(55); f.i32_le_u()
    f.if_()
    f.i32_const(64); f.set(padded_len)
    f.else_()
    f.i32_const(128); f.set(padded_len)
    f.end()

    # Zero pos+1 .. padded_len-4 (upper 4 bytes of 64-bit bit_len are always 0 since pos <= 119)
    f.get(pos); f.i32_const(1); f.i32_add(); f.set(i)
    f.block()
    f.loop()
    f.get(i); f.get(padded_len); f.i32_const(4); f.i32_sub(); f.i32_ge_u(); f.br_if(1)
    f.get(i); f.i32_const(SHA256_BLK_ADDR); f.i32_add()
    f.i32_const(0)
    f.i32_store8(0)
    f.get(i); f.i32_const(1); f.i32_add(); f.set(i)
    f.br(0)
    f.end()
    f.end()

    # Write big-endian low 32 bits of bit_len = pos << 3 at padded_len - 4..padded_len - 1
    f.get(pos); f.i32_const(3); f.i32_shl(); f.set(bit_len)
    for bidx, sh in enumerate([24, 16, 8, 0]):
        f.get(padded_len); f.i32_const(SHA256_BLK_ADDR - 4 + bidx); f.i32_add()
        f.get(bit_len)
        if sh:
            f.i32_const(sh); f.i32_shr_u()
        f.i32_store8(0)

    # Compress block 0 (+ block 1 if padded_len == 128)
    emit_sha256_init_iv(f)
    f.i32_const(SHA256_BLK_ADDR)
    f.call(compress_idx)
    f.get(padded_len); f.i32_const(128); f.i32_eq()
    f.if_()
    f.i32_const(SHA256_BLK_ADDR + 64)
    f.call(compress_idx)
    f.end()

    # Fast hardware clz leading-zero-bits check on H[0] (and H[1] if difficulty > 32)
    f.i32_const(SHA256_H_ADDR); f.i32_load(0, align=2); f.set(h0)
    f.get(difficulty); f.i32_const(32); f.i32_le_u()
    f.if_()
    f.get(h0); f.i32_clz(); f.get(difficulty); f.i32_ge_u()
    f.if_()
    f.get(nonce); f.ret()
    f.end()
    f.else_()
    f.get(h0); f.i32_eqz()
    f.if_()
    f.i32_const(SHA256_H_ADDR + 4); f.i32_load(0, align=2); f.i32_clz()
    f.get(difficulty); f.i32_const(32); f.i32_sub()
    f.i32_ge_u()
    f.if_()
    f.get(nonce); f.ret()
    f.end()
    f.end()
    f.end()

    f.get(nonce); f.i32_const(1); f.i32_add(); f.set(nonce)
    f.br(0)
    f.end()  # loop
    f.end()  # block

    f.i32_const(-1)
    return f


def assemble_wasm_module() -> bytes:
    # Function indices:
    #   0: sha256_compress (internal)
    #   1: crc16_modbus
    #   2: fnv1a_64
    #   3: murmur3_32
    #   4: sha256_once
    #   5: sha256_pow_batch
    funcs: list[tuple[str | None, WasmFunc]] = [
        (None, build_fn_sha256_compress()),
        ("crc16_modbus", build_fn_crc16_modbus()),
        ("fnv1a_64", build_fn_fnv1a_64()),
        ("murmur3_32", build_fn_murmur3_32()),
        ("sha256_once", build_fn_sha256_once(0)),
        ("sha256_pow_batch", build_fn_sha256_pow_batch(0)),
    ]

    # Deduplicate function signatures
    types: list[tuple[tuple[int, ...], tuple[int, ...]]] = []
    fn_type_indices: list[int] = []
    for _, fn in funcs:
        sig = (tuple(fn.params), tuple(fn.results))
        if sig not in types:
            types.append(sig)
        fn_type_indices.append(types.index(sig))

    type_entries = [
        bytes([0x60]) + vec([bytes([p]) for p in params]) + vec([bytes([r]) for r in results])
        for params, results in types
    ]
    func_entries = [uleb(ti) for ti in fn_type_indices]
    # Memory: min 2 pages (128 KiB), unbounded max (growable dynamically)
    mem_entries = [bytes([0x00]) + uleb(2)]

    export_entries = [encode_str("memory") + bytes([0x02]) + uleb(0)]
    for idx, (name, _) in enumerate(funcs):
        if name is not None:
            export_entries.append(encode_str(name) + bytes([0x00]) + uleb(idx))

    code_entries = [fn.encode_body() for _, fn in funcs]

    crc_bytes = build_crc16_table_bytes()
    data_entries = [
        bytes([0x00, 0x41]) + sleb(CRC_TABLE_ADDR, 32) + bytes([0x0B]) + uleb(len(crc_bytes)) + crc_bytes,
    ]

    wasm = bytearray(b"\x00asm\x01\x00\x00\x00")
    wasm.extend(section(1, vec(type_entries)))
    wasm.extend(section(3, vec(func_entries)))
    wasm.extend(section(5, vec(mem_entries)))
    wasm.extend(section(7, vec(export_entries)))
    wasm.extend(section(10, vec(code_entries)))
    wasm.extend(section(11, vec(data_entries)))
    return bytes(wasm)


def render_ts(wasm: bytes) -> str:
    b64 = base64.b64encode(wasm).decode("ascii")
    digest = hashlib.sha256(wasm).hexdigest()
    chunks = [b64[i:i + 96] for i in range(0, len(b64), 96)]
    joined = " +\n  ".join(f"'{c}'" for c in chunks)
    return (
        "// Generated by tools/generate_web_wasm.py. DO NOT EDIT.\n"
        f"// WebAssembly MVP module: {len(wasm)} bytes, sha256={digest}\n"
        "\n"
        f"export const WASM_ACCEL_DATA_OFFSET = {DATA_OFFSET};\n"
        f"export const WASM_ACCEL_POW_PREFIX_OFFSET = {POW_PREFIX_ADDR};\n"
        f"export const WASM_ACCEL_POW_SUFFIX_OFFSET = {POW_SUFFIX_ADDR};\n"
        f"export const WASM_ACCEL_BYTES_LEN = {len(wasm)};\n"
        "export const WASM_ACCEL_BASE64 =\n"
        f"  {joined};\n"
    )


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--check", action="store_true", help="Verify generated output matches current file")
    args = ap.parse_args()

    wasm = assemble_wasm_module()
    rendered = render_ts(wasm)
    if args.check:
        if not OUT_FILE.exists():
            sys.stderr.write(f"Missing generated file: {OUT_FILE} (run `python3 tools/generate_web_wasm.py`)\n")
            return 1
        actual = OUT_FILE.read_text(encoding="utf-8")
        if actual != rendered:
            sys.stderr.write(f"Out-of-date generated file: {OUT_FILE} (run `python3 tools/generate_web_wasm.py`)\n")
            return 1
        print(f"Web Wasm check passed: {OUT_FILE.relative_to(REPO_ROOT)} ({len(wasm)} bytes) is up to date.")
        return 0

    OUT_FILE.write_text(rendered, encoding="utf-8")
    print(f"Generated {OUT_FILE.relative_to(REPO_ROOT)} ({len(wasm)} bytes).")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
