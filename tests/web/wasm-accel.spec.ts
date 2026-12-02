import assert from 'node:assert/strict'
import crypto from 'node:crypto'
import { test } from '@playwright/test'
import { decodeFrame, encodeFrame, encodePod, ProtocolError } from '../../web/src/Contracts/aeds'
import { decodePod, PodReader, PodWriter, toHex, writePod } from '../../web/src/Contracts/binary'
import { analyzeQuery, hashTerm32, hashTerm64 } from '../../web/src/Contracts/search-analyzer'
import {
  crc16Wasm,
  fnv1a64Wasm,
  isWasmAccelReady,
  murmur32Wasm,
  sha256OnceWasm,
  solvePowBatchWasm,
} from '../../web/src/Contracts/wasm-accel'
import { FrameType } from '../../web/src/Contracts/wire.generated'

function refCrc16(payload: Uint8Array): number {
  let crc = 0xffff
  for (const byte of payload) {
    crc ^= byte
    for (let bit = 0; bit < 8; bit++) crc = (crc >>> 1) ^ ((crc & 1) ? 0xa001 : 0)
  }
  return crc
}

function refFnv1a64(bytes: Uint8Array): bigint {
  let h = 14695981039346656037n
  for (const byte of bytes) h = ((h ^ BigInt(byte)) * 1099511628211n) & 0xffffffffffffffffn
  return h
}

function refMurmur32(bytes: Uint8Array): number {
  let hash = 0
  let at = 0
  const view = new DataView(bytes.buffer, bytes.byteOffset, bytes.byteLength)
  const rotate = (v: number, b: number) => (v << b) | (v >>> (32 - b))
  const mix = (v: number) => Math.imul(rotate(Math.imul(v, 0xcc9e2d51), 15), 0x1b873593)
  while (bytes.length - at >= 4) {
    hash ^= mix(view.getUint32(at, true))
    hash = (Math.imul(rotate(hash, 13), 5) + 0xe6546b64) | 0
    at += 4
  }
  let tail = 0
  for (let i = 0; at + i < bytes.length; i++) tail |= bytes[at + i] << (8 * i)
  hash ^= mix(tail) ^ bytes.length
  hash = Math.imul(hash ^ (hash >>> 16), 0x85ebca6b)
  hash = Math.imul(hash ^ (hash >>> 13), 0xc2b2ae35)
  return (hash ^ (hash >>> 16)) >>> 0
}

test('WebAssembly kernel matches FIPS SHA-256, PoW, CRC-16, FNV-1a-64, and Murmur3-32', () => {
  assert.equal(isWasmAccelReady(), true)

  // 1. SHA-256 across empty, block-boundary, multi-block, and memory-growth sizes
  for (const length of [0, 1, 3, 55, 56, 63, 64, 65, 119, 120, 128, 1024, 70_000]) {
    const buf = new Uint8Array(length)
    for (let i = 0; i < length; i++) buf[i] = (i * 31 + 17) & 0xff
    const got = sha256OnceWasm(buf)
    assert.ok(got !== null)
    const expected = crypto.createHash('sha256').update(buf).digest()
    assert.equal(toHex(got), expected.toString('hex'))
  }

  // 2. Batched SHA-256 PoW solver parity with Node crypto
  const salt = '0123456789abcdef0123456789abcdef'
  const clientNonce = 'fedcba9876543210fedcba9876543210'
  const prefix = new TextEncoder().encode(`${salt}:`)
  const suffix = new TextEncoder().encode(`:${clientNonce}`)
  for (const difficulty of [8, 12, 16]) {
    const nonce = solvePowBatchWasm(prefix, suffix, 0, 131_072, difficulty)
    assert.ok(nonce !== null && nonce >= 0)
    const digest = crypto.createHash('sha256').update(`${salt}:${nonce}:${clientNonce}`).digest()
    const whole = Math.floor(difficulty / 8)
    const rem = difficulty % 8
    for (let i = 0; i < whole; i++) assert.equal(digest[i], 0)
    if (rem > 0) assert.equal(digest[whole] >>> (8 - rem), 0)
  }

  // 3. CRC-16/MODBUS parity including > 64 KiB dynamic memory growth
  for (const length of [0, 1, 7, 8, 9, 255, 256, 257, 4096, 131_072]) {
    const buf = new Uint8Array(length)
    for (let i = 0; i < length; i++) buf[i] = (i * 73 + 5) & 0xff
    assert.equal(crc16Wasm(buf), refCrc16(buf))
  }

  // 4. FNV-1a-64 & Murmur3-32 parity with search-analyzer exports
  const samples = ['', 'a', 'ab', 'abc', 'abcd', 'FsusBlogV3', '中文搜索分析🚀', 'a'.repeat(160)]
  for (const sample of samples) {
    const bytes = new TextEncoder().encode(sample)
    assert.equal(fnv1a64Wasm(bytes), refFnv1a64(bytes))
    assert.equal(murmur32Wasm(bytes), refMurmur32(bytes))
    assert.equal(hashTerm64(sample), refFnv1a64(bytes))
    assert.equal(hashTerm32(sample), refMurmur32(bytes))
  }

  const analyzed = analyzeQuery('FsusBlogV3 WebAssembly 性能优化')
  assert.ok(analyzed.tokens.length > 0)
  for (const tok of analyzed.tokens) {
    const b = new TextEncoder().encode(tok.term)
    assert.equal(tok.key, refFnv1a64(b))
    assert.equal(tok.hash32, refMurmur32(b))
  }
})

test('Zero-copy PodReader, single-buffer PodWriter, and in-place encodePod preserve exact wire semantics', () => {
  const sampleUuid = 'a1b2c3d4-e5f6-4789-abcd-0123456789ef'
  const rawBytes = new Uint8Array([0, 1, 2, 127, 128, 255])
  const largeText = '性能极致优化🚀'.repeat(80)

  const writeAll = (w: PodWriter) => {
    w.u8(240)
      .bool(true)
      .bool(false)
      .i32(-123_456_789)
      .i64(-9_007_199_254_740_991n)
      .i64(9_223_372_036_854_775_807n)
      .uuid(sampleUuid)
      .text('', 16)
      .text(largeText, 4096)
      .bytes(rawBytes)
      .optional('present', (pw, v) => pw.text(v, 32))
      .optional<string>(null, (pw, v) => pw.text(v, 32))
      .i32s([1, -2, 300, 0x7fffffff], 16)
  }

  const podBytes = writePod(writeAll)
  const frameViaEncodeFrame = encodeFrame(FrameType.ArticleDetail, podBytes)
  const frameViaEncodePod = encodePod(FrameType.ArticleDetail, writeAll)
  assert.deepEqual(frameViaEncodePod, frameViaEncodeFrame)
  assert.equal(frameViaEncodePod.buffer.byteLength, frameViaEncodePod.byteLength)

  const decoded = decodeFrame(frameViaEncodePod, FrameType.ArticleDetail)
  const result = decodePod(decoded.payload, (r: PodReader) => ({
    u8: r.u8(),
    b1: r.bool(),
    b2: r.bool(),
    i32: r.i32(),
    i64a: r.i64(),
    i64b: r.i64(),
    uuid: r.uuid(),
    empty: r.text(16),
    large: r.text(4096),
    bytes: Array.from(r.bytes(32)),
    opt1: r.optional(pr => pr.text(32)),
    opt2: r.optional(pr => pr.text(32)),
    i32s: r.i32s(16),
  }))

  assert.deepEqual(result, {
    u8: 240,
    b1: true,
    b2: false,
    i32: -123_456_789,
    i64a: -9_007_199_254_740_991n,
    i64b: 9_223_372_036_854_775_807n,
    uuid: sampleUuid,
    empty: '',
    large: largeText,
    bytes: Array.from(rawBytes),
    opt1: 'present',
    opt2: null,
    i32s: [1, -2, 300, 0x7fffffff],
  })

  // Unpaired UTF-16 surrogate rejection & invalid UUID rejection
  assert.throws(() => writePod(w => w.text('\ud800', 16)), ProtocolError)
  assert.throws(() => writePod(w => w.text('ok\udfff', 16)), ProtocolError)
  assert.throws(() => writePod(w => w.uuid('not-a-uuid')), ProtocolError)
  assert.throws(() => writePod(w => w.uuid('g1b2c3d4-e5f6-4789-abcd-0123456789ef')), ProtocolError)
  assert.throws(() => decodePod(new Uint8Array([1, 2]), r => r.u8()), ProtocolError)
  assert.throws(() => decodePod(new Uint8Array([1]), r => r.i32()), ProtocolError)
})
