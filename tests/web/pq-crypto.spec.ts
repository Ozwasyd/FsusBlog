import assert from 'node:assert/strict'
import { createHash, randomBytes } from 'node:crypto'
import { test } from '@playwright/test'
import {
  ML_DSA_65_PK_BYTES,
  ML_DSA_65_SIG_BYTES,
  ML_DSA_65_SK_BYTES,
  getPqWasmModule,
  initPqWasmFromModule,
  mlDsa65GenerateKeypair,
  mlDsa65KeygenFromSeed,
  mlDsa65SignFromSeed,
  mlDsa65SignFromSk,
  mlDsa65Verify,
  parseMlDsa65Spki,
  sha384OnceWasm,
  solvePowSha384BatchWasm,
  wipeMlDsa65SignCache,
} from '../../web/contracts/pq-crypto.generated'

const utf8 = new TextEncoder()

test('Wasm ML-DSA-65 keygen, hedged & deterministic signing, and strict tamper rejection', async () => {
  const seed = new Uint8Array(32)
  for (let i = 0; i < 32; i++) seed[i] = (i * 17 + 3) & 0xff

  const { publicKey, secretKey } = await mlDsa65KeygenFromSeed(seed)
  assert.equal(publicKey.byteLength, ML_DSA_65_PK_BYTES)
  assert.equal(secretKey.byteLength, ML_DSA_65_SK_BYTES)

  const msg = utf8.encode('fsusblog-v3-pqc-wasm-kat-message')
  const ctx = utf8.encode('fsus:device-pq:v1')
  const zeroRnd = new Uint8Array(32)

  // Deterministic seed-based signing matches sk-based signing bit-for-bit across cache hit, wipe, and eviction
  const sigFromSeed = await mlDsa65SignFromSeed(seed, msg, ctx, zeroRnd)
  const sigCached = await mlDsa65SignFromSeed(seed, msg, ctx, zeroRnd)
  await wipeMlDsa65SignCache()
  const sigAfterWipe = await mlDsa65SignFromSeed(seed, msg, ctx, zeroRnd)
  const sigFromSk = await mlDsa65SignFromSk(secretKey, msg, ctx, zeroRnd, true)
  assert.equal(sigFromSeed.byteLength, ML_DSA_65_SIG_BYTES)
  assert.deepEqual(sigFromSeed, sigCached)
  assert.deepEqual(sigFromSeed, sigAfterWipe)
  assert.deepEqual(sigFromSeed, sigFromSk)
  assert.equal(await mlDsa65Verify(publicKey, msg, sigFromSeed, ctx), true)

  // Context mismatch must fail closed
  assert.equal(await mlDsa65Verify(publicKey, msg, sigFromSeed, utf8.encode('fsus:wrong:v1')), false)

  // 1-bit tamper in message or signature must fail closed
  const badMsg = msg.slice()
  badMsg[0] ^= 0x01
  assert.equal(await mlDsa65Verify(publicKey, badMsg, sigFromSeed, ctx), false)

  const badSig = sigFromSeed.slice()
  badSig[48] ^= 0x80
  assert.equal(await mlDsa65Verify(publicKey, msg, badSig, ctx), false)

  // Randomized keygen roundtrip + public verify-key cache hit/miss parity
  const fresh = await mlDsa65GenerateKeypair()
  const sig2 = await mlDsa65SignFromSeed(fresh.seed, msg, ctx)
  assert.equal(await mlDsa65Verify(fresh.publicKey, msg, sig2, ctx), true)
  // Cache hit on fresh.publicKey, then reload publicKey, then reject cross-key signature
  assert.equal(await mlDsa65Verify(fresh.publicKey, msg, sig2, ctx), true)
  assert.equal(await mlDsa65Verify(publicKey, msg, sigFromSeed, ctx), true)
  assert.equal(await mlDsa65Verify(publicKey, msg, sig2, ctx), false)
  assert.equal(await mlDsa65Verify(fresh.publicKey, msg, sigFromSeed, ctx), false)
  // Re-signing with original seed after cache eviction produces exact bit-identical signature
  const sigAfterEvict = await mlDsa65SignFromSeed(seed, msg, ctx, zeroRnd)
  assert.deepEqual(sigAfterEvict, sigFromSeed)
  await wipeMlDsa65SignCache()
})

test('RFC 9881 ML-DSA-65 SPKI parser validates OID 2.16.840.1.101.3.4.3.18', async () => {
  const { publicKey } = await mlDsa65GenerateKeypair()
  const prefix = new Uint8Array([
    0x30, 0x82, 0x07, 0xb2,
    0x30, 0x0b, 0x06, 0x09, 0x60, 0x86, 0x48, 0x01, 0x65, 0x03, 0x04, 0x03, 0x12,
    0x03, 0x82, 0x07, 0xa1, 0x00,
  ])
  const spki = new Uint8Array(prefix.length + publicKey.length)
  spki.set(prefix, 0)
  spki.set(publicKey, prefix.length)

  assert.deepEqual(parseMlDsa65Spki(spki), publicKey)
  assert.deepEqual(parseMlDsa65Spki(publicKey), publicKey)

  // Tampered OID must fail closed
  const badSpki = spki.slice()
  badSpki[16] = 0x11
  assert.equal(parseMlDsa65Spki(badSpki), null)
})

test('Wasm SHA-384 and batched SHA-384 PoW solver match OpenSSL SHA-384', async () => {
  for (const input of [new Uint8Array(0), utf8.encode('abc'), randomBytes(127), randomBytes(128), randomBytes(257)]) {
    const got = Buffer.from(await sha384OnceWasm(input)).toString('hex')
    const exp = createHash('sha384').update(input).digest('hex')
    assert.equal(got, exp)
  }

  const cases: ReadonlyArray<{ prefix: Uint8Array; suffix: Uint8Array; start: number; count: number; diff: number }> = [
    // Standard 1-block PoW
    {
      prefix: utf8.encode('a1b2c3d4e5f60718293a4b5c6d7e8f90:'),
      suffix: utf8.encode(':09f8e7d6c5b4a39281706f5e4d3c2b1a'),
      start: 0,
      count: 100_000,
      diff: 10,
    },
    // Long >= 128-byte prefix (triggers block-0 midstate precomputation)
    {
      prefix: utf8.encode('fsusblog:v3:pow:midstate:'.repeat(6) + ':'),
      suffix: new Uint8Array(0),
      start: 97,
      count: 99_999, // odd count + crosses 99 -> 100 decimal carry
      diff: 10,
    },
    // Crosses exact 111 -> 112 byte 1-block/2-block boundary at nonce 9 -> 10
    {
      prefix: utf8.encode('p'.repeat(107) + ':'),
      suffix: utf8.encode(':ss'),
      start: 8,
      count: 100_001,
      diff: 10,
    },
  ]

  for (const tc of cases) {
    const nonce = await solvePowSha384BatchWasm(tc.prefix, tc.suffix, tc.start, tc.count, tc.diff)
    assert.ok(nonce !== null && nonce >= tc.start, 'Expected SHA-384 PoW solution')
    const digest = createHash('sha384')
      .update(Buffer.concat([Buffer.from(tc.prefix), Buffer.from(String(nonce)), Buffer.from(tc.suffix)]))
      .digest()
    assert.equal(digest[0], 0)
    assert.equal(digest[1] >>> 6, 0)
  }

  // Exact lowest-nonce parity across 4-way (20-nonce) batches and decimal carry boundaries
  for (let seed = 0; seed < 12; seed++) {
    const prefix = utf8.encode(`fsus:p37:x4:${seed}:`)
    const suffix = utf8.encode(':end')
    const start = seed % 2 === 0 ? 10 : 75
    const count = 60
    const diff = 3
    let expected: number | null = null
    for (let n = start; n < start + count; n++) {
      const h = createHash('sha384').update(prefix).update(String(n)).update(suffix).digest()
      if ((h[0] >>> (8 - diff)) === 0) {
        expected = n
        break
      }
    }
    const actual = await solvePowSha384BatchWasm(prefix, suffix, start, count, diff)
    assert.equal(actual, expected, `4-way PoW lowest-nonce mismatch for seed=${seed}`)
  }

  // Phase 45: 4-way SIMD128 2-block (tail >= 112B), block-boundary-straddling (tail_len=127B), & midstate exact parity
  const twoBlockCases: ReadonlyArray<{ prefix: Uint8Array; suffix: Uint8Array; start: number; count: number; diff: number; label: string }> = [
    { prefix: utf8.encode('p'.repeat(110) + ':'), suffix: utf8.encode(':end'), start: 10, count: 64, diff: 3, label: '2blk-117B' },
    { prefix: utf8.encode('q'.repeat(126) + ':'), suffix: utf8.encode(':s'), start: 97, count: 64, diff: 3, label: 'straddle-127B' },
    { prefix: utf8.encode('m'.repeat(160) + ':'), suffix: utf8.encode(':tail'), start: 100, count: 64, diff: 3, label: 'midstate-1blk' },
    { prefix: utf8.encode('z'.repeat(120) + ':'), suffix: utf8.encode(':' + 'y'.repeat(16)), start: 995, count: 48, diff: 4, label: '2blk-decade-carry' },
  ]
  for (const tc of twoBlockCases) {
    let expected: number | null = null
    for (let n = tc.start; n < tc.start + tc.count; n++) {
      const h = createHash('sha384').update(tc.prefix).update(String(n)).update(tc.suffix).digest()
      if ((h[0] >>> (8 - tc.diff)) === 0) {
        expected = n
        break
      }
    }
    const actual = await solvePowSha384BatchWasm(tc.prefix, tc.suffix, tc.start, tc.count, tc.diff)
    assert.equal(actual, expected, `Phase 45 2-block 4-way PoW mismatch for ${tc.label}`)
  }
  // Fail-closed on oversized prefix+suffix > 220 B
  assert.equal(await solvePowSha384BatchWasm(utf8.encode('m'.repeat(221)), new Uint8Array(0), 0, 64, 1), null)
})

test('Phase 49: compiled WebAssembly.Module sharing & intra-block SHA-384 PoW midstate skip_rounds={0,4,8}', async () => {
  const mod = await getPqWasmModule()
  assert.ok(mod instanceof WebAssembly.Module)
  await initPqWasmFromModule(mod)

  // Verify skip_rounds=0 (<32B), skip_rounds=4 (32..63B, e.g. 33B scoped PoW), and skip_rounds=8 (>=64B)
  // across both 1-block and 2-block inputs against OpenSSL SHA-384.
  const midstateCases: ReadonlyArray<{ prefix: Uint8Array; suffix: Uint8Array; start: number; count: number; diff: number; label: string }> = [
    { prefix: utf8.encode('short:'), suffix: utf8.encode(':s'), start: 0, count: 64, diff: 4, label: 'skip0-1blk' },
    { prefix: utf8.encode('a'.repeat(32) + ':'), suffix: utf8.encode(':end'), start: 7, count: 64, diff: 4, label: 'skip4-33B-1blk' },
    { prefix: utf8.encode('b'.repeat(64) + ':'), suffix: utf8.encode(':end'), start: 95, count: 64, diff: 4, label: 'skip8-65B-1blk' },
    { prefix: utf8.encode('c'.repeat(64) + ':'), suffix: utf8.encode(':' + 'd'.repeat(55)), start: 98, count: 64, diff: 4, label: 'skip8-2blk' },
    { prefix: utf8.encode('e'.repeat(160) + ':'), suffix: utf8.encode(':f'), start: 996, count: 64, diff: 4, label: 'blk0-plus-skip4' },
    { prefix: utf8.encode('g'.repeat(192) + ':'), suffix: utf8.encode(':h'), start: 996, count: 64, diff: 4, label: 'blk0-plus-skip8' },
  ]
  for (const tc of midstateCases) {
    let expected: number | null = null
    for (let n = tc.start; n < tc.start + tc.count; n++) {
      const h = createHash('sha384').update(tc.prefix).update(String(n)).update(tc.suffix).digest()
      if ((h[0] >>> (8 - tc.diff)) === 0) {
        expected = n
        break
      }
    }
    const actual = await solvePowSha384BatchWasm(tc.prefix, tc.suffix, tc.start, tc.count, tc.diff)
    assert.equal(actual, expected, `Phase 49 intra-block midstate mismatch for ${tc.label}`)
  }
})

test('Phase 53: fused 3-pass NTT ML-DSA-65 speculative masking & SHA-384 PoW skip_rounds=12 parity', async () => {
  const seed = new Uint8Array(32)
  for (let i = 0; i < 32; i++) seed[i] = (i * 29 + 7) & 0xff
  const { publicKey, secretKey } = await mlDsa65KeygenFromSeed(seed)
  const zeroRnd = new Uint8Array(32)

  // Exercise multiple messages so rejection-sampling hits both even and odd kappa attempts
  // (verifying speculative 2-way mask expansion and L1d-shrunk DsaWorkspace reuse).
  for (let idx = 0; idx < 12; idx++) {
    const msg = utf8.encode(`fsusblog-phase53-mldsa-msg-${idx}-speculative-ntt-verification`)
    const ctx = utf8.encode(`ctx-${idx}`)
    const sigFromSeed = await mlDsa65SignFromSeed(seed, msg, ctx, zeroRnd)
    const sigFromSk = await mlDsa65SignFromSk(secretKey, msg, ctx, zeroRnd, true)
    assert.deepEqual(sigFromSeed, sigFromSk, `deterministic seed vs sk mismatch on msg ${idx}`)
    assert.equal(await mlDsa65Verify(publicKey, msg, sigFromSeed, ctx, true), true)
    const badMsg = new Uint8Array(msg)
    badMsg[0] ^= 0x01
    assert.equal(await mlDsa65Verify(publicKey, badMsg, sigFromSeed, ctx, true), false)
  }

  // SHA-384 PoW skip_rounds=12 (96..127B in current block) across 1-block and 2-block boundaries
  const skip12Cases: ReadonlyArray<{ prefix: Uint8Array; suffix: Uint8Array; start: number; count: number; diff: number; label: string }> = [
    { prefix: utf8.encode('p'.repeat(97)), suffix: utf8.encode(':ok'), start: 0, count: 64, diff: 4, label: 'skip12-97B-1blk' },
    { prefix: utf8.encode('q'.repeat(104)), suffix: utf8.encode(':' + 'r'.repeat(24)), start: 94, count: 64, diff: 4, label: 'skip12-104B-2blk' },
    { prefix: utf8.encode('s'.repeat(110)), suffix: utf8.encode(':end'), start: 995, count: 64, diff: 4, label: 'skip12-110B-len-cross' },
  ]
  for (const tc of skip12Cases) {
    let expected: number | null = null
    for (let n = tc.start; n < tc.start + tc.count; n++) {
      const h = createHash('sha384').update(tc.prefix).update(String(n)).update(tc.suffix).digest()
      if ((h[0] >>> (8 - tc.diff)) === 0) {
        expected = n
        break
      }
    }
    const actual = await solvePowSha384BatchWasm(tc.prefix, tc.suffix, tc.start, tc.count, tc.diff)
    assert.equal(actual, expected, `Phase 53 skip_rounds=12 mismatch for ${tc.label}`)
  }
})

test('Wave 17F: 3-way hybrid SHA-384 PoW lowest-nonce tie-break & const-Block-1 wk1 parity', async () => {
  // Exercise all 30 lane positions (SIMD lanes 0..19 + scalar lane 20..29) and const Block-1 wk1[0..79]
  // at low difficulty (diff=2..4) so multiple lanes match within the same 30-nonce batch.
  const cases: ReadonlyArray<{ prefix: Uint8Array; suffix: Uint8Array; start: number; count: number; diff: number; label: string }> = [
    { prefix: utf8.encode('w17f-1blk:'), suffix: utf8.encode(':end'), start: 1000, count: 90, diff: 3, label: '1blk-30lane' },
    { prefix: utf8.encode('w17f-1blk-tie:'), suffix: utf8.encode(':s'), start: 10000, count: 90, diff: 2, label: '1blk-tie' },
    { prefix: utf8.encode('a'.repeat(108) + ':'), suffix: utf8.encode(':tail-12345678901234'), start: 1000, count: 90, diff: 3, label: '2blk-const-wk1' },
    { prefix: utf8.encode('b'.repeat(118) + ':'), suffix: utf8.encode(':tail-12345678901234'), start: 1000, count: 90, diff: 2, label: '2blk-straddle-tie' },
    { prefix: utf8.encode('c'.repeat(199) + ':'), suffix: utf8.encode(':tail-12345678901234'), start: 1000, count: 90, diff: 3, label: 'midstate-max220' },
  ]
  for (const tc of cases) {
    // Sweep starting offsets across 30-nonce batch alignment boundaries
    for (const shift of [0, 7, 19, 20, 29]) {
      const start = tc.start + shift
      let expected: number | null = null
      for (let n = start; n < start + tc.count; n++) {
        const h = createHash('sha384').update(tc.prefix).update(String(n)).update(tc.suffix).digest()
        if ((h[0] >>> (8 - tc.diff)) === 0) {
          expected = n
          break
        }
      }
      assert.ok(expected !== null, `expected match for ${tc.label}+${shift}`)
      const actual = await solvePowSha384BatchWasm(tc.prefix, tc.suffix, start, tc.count, tc.diff)
      assert.equal(actual, expected, `Wave 17F 3-way hybrid mismatch for ${tc.label}+${shift}`)
    }
  }
})
