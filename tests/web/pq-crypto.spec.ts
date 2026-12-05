import assert from 'node:assert/strict'
import { createHash, randomBytes } from 'node:crypto'
import { test } from '@playwright/test'
import {
  ML_DSA_65_PK_BYTES,
  ML_DSA_65_SIG_BYTES,
  ML_DSA_65_SK_BYTES,
  mlDsa65GenerateKeypair,
  mlDsa65KeygenFromSeed,
  mlDsa65SignFromSeed,
  mlDsa65SignFromSk,
  mlDsa65Verify,
  parseMlDsa65Spki,
  sha384OnceWasm,
  solvePowSha384BatchWasm,
} from '../../web/src/Contracts/pq-crypto.generated'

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

  // Deterministic seed-based signing matches sk-based signing bit-for-bit
  const sigFromSeed = await mlDsa65SignFromSeed(seed, msg, ctx, zeroRnd)
  const sigFromSk = await mlDsa65SignFromSk(secretKey, msg, ctx, zeroRnd, true)
  assert.equal(sigFromSeed.byteLength, ML_DSA_65_SIG_BYTES)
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

  // Randomized keygen roundtrip
  const fresh = await mlDsa65GenerateKeypair()
  const sig2 = await mlDsa65SignFromSeed(fresh.seed, msg, ctx)
  assert.equal(await mlDsa65Verify(fresh.publicKey, msg, sig2, ctx), true)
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
  for (const input of [new Uint8Array(0), utf8.encode('abc'), randomBytes(257)]) {
    const got = Buffer.from(await sha384OnceWasm(input)).toString('hex')
    const exp = createHash('sha384').update(input).digest('hex')
    assert.equal(got, exp)
  }

  const prefix = utf8.encode('a1b2c3d4e5f60718293a4b5c6d7e8f90:')
  const suffix = utf8.encode(':09f8e7d6c5b4a39281706f5e4d3c2b1a')
  const nonce = await solvePowSha384BatchWasm(prefix, suffix, 0, 100_000, 10)
  assert.ok(nonce !== null && nonce >= 0, 'Expected SHA-384 PoW solution')
  const digest = createHash('sha384')
    .update(Buffer.concat([Buffer.from(prefix), Buffer.from(String(nonce)), Buffer.from(suffix)]))
    .digest()
  assert.equal(digest[0], 0)
  assert.equal(digest[1] >>> 6, 0)
})
