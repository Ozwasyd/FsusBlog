import { toHex } from './binary.ts'
import type { Article } from './public-articles.ts'
import { managedArticleCoverDigest } from './published-media.ts'

let pqCryptoModulePromise: Promise<typeof import('./pq-crypto.generated.ts')> | null = null
function loadPqCrypto() {
  return (pqCryptoModulePromise ??= import('./pq-crypto.generated.ts'))
}

const keysPath = '/integrity/v2/keys.json'
const algorithm = 'ML_DSA_65'
const proofContextV3 = new TextEncoder().encode('fsusblog:publication-proof:v3')
const proofContextV4 = new TextEncoder().encode('fsusblog:publication-proof:v4')
const encoder = new TextEncoder()
const lowerHex96 = /^[a-f0-9]{96}$/
const keyIdPattern = /^[A-Za-z0-9_.-]{1,128}$/

export class PublicationProofError extends Error {
  readonly reason: 'unavailable' | 'invalid'
  constructor(reason: 'unavailable' | 'invalid') { super(reason); this.reason = reason }
}

function check(value: unknown): asserts value { if (!value) throw new PublicationProofError('invalid') }
function record(value: unknown): Record<string, unknown> {
  check(value !== null && typeof value === 'object' && !Array.isArray(value))
  return value as Record<string, unknown>
}
const validId = (v: unknown): v is string => typeof v === 'string' && keyIdPattern.test(v)
const validHex96 = (v: unknown): v is string => typeof v === 'string' && lowerHex96.test(v)

const HEX_NIBBLE = (() => {
  const lut = new Int8Array(128).fill(-1)
  for (let i = 0; i <= 9; i++) lut[48 + i] = i
  for (let i = 0; i < 6; i++) {
    lut[65 + i] = 10 + i
    lut[97 + i] = 10 + i
  }
  return lut
})()

function fromHex(hex: string): Uint8Array<ArrayBuffer> {
  check(typeof hex === 'string' && (hex.length & 1) === 0 && hex.length > 0)
  const out = new Uint8Array(new ArrayBuffer(hex.length >>> 1))
  for (let i = 0, j = 0; i < out.length; i++, j += 2) {
    const c1 = hex.charCodeAt(j)
    const c2 = hex.charCodeAt(j + 1)
    const hi = c1 < 128 ? HEX_NIBBLE[c1] : -1
    const lo = c2 < 128 ? HEX_NIBBLE[c2] : -1
    check(hi >= 0 && lo >= 0)
    out[i] = (hi << 4) | lo
  }
  return out
}

type Uint8ArrayCtorBase64 = typeof Uint8Array & {
  fromBase64?: (value: string, options?: { alphabet?: 'base64' | 'base64url' }) => Uint8Array<ArrayBuffer>
}

function fromBase64Url(value: unknown): Uint8Array<ArrayBuffer> {
  check(typeof value === 'string' && value.length > 0 && /^[A-Za-z0-9_-]+$/.test(value))
  const native = (Uint8Array as Uint8ArrayCtorBase64).fromBase64
  if (typeof native === 'function') {
    try {
      return native.call(Uint8Array, value, { alphabet: 'base64url' })
    } catch {
      throw new PublicationProofError('invalid')
    }
  }
  const norm = value.replace(/-/g, '+').replace(/_/g, '/')
  const pad = norm.length % 4 === 0 ? '' : '='.repeat(4 - (norm.length % 4))
  const bin = atob(norm + pad)
  const out = new Uint8Array(new ArrayBuffer(bin.length))
  for (let i = 0; i < bin.length; i++) out[i] = bin.charCodeAt(i)
  return out
}

async function sha384Hex(bytes: Uint8Array): Promise<string> {
  const { sha384OnceWasm } = await loadPqCrypto()
  return toHex(await sha384OnceWasm(bytes))
}

function writeI32Le(buf: Uint8Array, off: number, v: number): void {
  buf[off] = v & 0xff
  buf[off + 1] = (v >>> 8) & 0xff
  buf[off + 2] = (v >>> 16) & 0xff
  buf[off + 3] = (v >>> 24) & 0xff
}

function writeU32Le(buf: Uint8Array, off: number, v: number): void {
  buf[off] = v & 0xff
  buf[off + 1] = (v >>> 8) & 0xff
  buf[off + 2] = (v >>> 16) & 0xff
  buf[off + 3] = (v >>> 24) & 0xff
}

function writeI64Le(buf: Uint8Array, off: number, v: bigint): void {
  const lo = Number(v & 0xffffffffn)
  const hi = Number((v >> 32n) & 0xffffffffn)
  buf[off] = lo & 0xff
  buf[off + 1] = (lo >>> 8) & 0xff
  buf[off + 2] = (lo >>> 16) & 0xff
  buf[off + 3] = (lo >>> 24) & 0xff
  buf[off + 4] = hi & 0xff
  buf[off + 5] = (hi >>> 8) & 0xff
  buf[off + 6] = (hi >>> 16) & 0xff
  buf[off + 7] = (hi >>> 24) & 0xff
}

export async function articlePublicationDigests(
  article: Article,
  canonicalVersion: 3 | 4 = 4,
): Promise<{ content: string; policy: string; backdropSha384: string }> {
  const rights = article.rights
  check(rights && typeof article.publishedAt === 'number' && Number.isSafeInteger(article.publishedAt))
  const publishedAtMs = article.publishedAt
  const cover = managedArticleCoverDigest(article)
  check(article.coverImageUrl === '' || validHex96(cover))
  const tagIds = [...new Set(article.tags.map(tag => tag.id))].sort((a, b) => a - b)

  const backdropBytes = canonicalVersion >= 4 && article.backdropPack && article.backdropPack.length > 0
    ? await (await loadPqCrypto()).sha384OnceWasm(article.backdropPack)
    : new Uint8Array(0)
  const backdropSha384 = backdropBytes.length > 0 ? toHex(backdropBytes) : ''

  const domain = encoder.encode(
    canonicalVersion >= 4 ? 'fsusblog-article-canonical-v5-sha384' : 'fsusblog-article-canonical-v4-sha384',
  )
  const titleB = encoder.encode(article.title)
  const bodyB = encoder.encode(article.body)
  const summaryB = encoder.encode(article.summary ?? '')
  const backdropExtra = canonicalVersion >= 4 ? 4 + backdropBytes.length : 0
  const totalLen = domain.length + 28 + tagIds.length * 4 + 4 + titleB.length + 4 + bodyB.length + 4 + summaryB.length + backdropExtra
  const buf = new Uint8Array(new ArrayBuffer(totalLen))
  let pos = 0
  buf.set(domain, pos); pos += domain.length
  writeI32Le(buf, pos, article.id); pos += 4
  writeI64Le(buf, pos, BigInt(article.revision)); pos += 8
  writeI64Le(buf, pos, BigInt(publishedAtMs)); pos += 8
  writeI32Le(buf, pos, article.category.id); pos += 4
  writeI32Le(buf, pos, tagIds.length); pos += 4
  for (const tid of tagIds) {
    writeI32Le(buf, pos, tid); pos += 4
  }
  for (const part of [titleB, bodyB, summaryB]) {
    writeU32Le(buf, pos, part.length); pos += 4
    buf.set(part, pos); pos += part.length
  }
  if (canonicalVersion >= 4) {
    writeU32Le(buf, pos, backdropBytes.length); pos += 4
    if (backdropBytes.length > 0) {
      buf.set(backdropBytes, pos); pos += backdropBytes.length
    }
  }

  const content = await sha384Hex(buf)
  const policy = await sha384Hex(encoder.encode(`rights:${rights.snapshotId}:${article.publication}`))
  return { content, policy, backdropSha384 }
}

export const publicationProofPath = (article: Article): string =>
  `/integrity/v2/article/${article.id}/${article.publication}/rights.json`

export const dailyPublicationProofPath = (article: Article): string =>
  `/integrity/v2/article/${article.id}/${article.publication}/daily-proof.json`

async function readJson(path: string, maxBytes: number, signal: AbortSignal): Promise<string> {
  let response: Response
  try {
    response = await fetch(path, {
      cache: 'no-store', credentials: 'omit', redirect: 'error', headers: { Accept: 'application/json' }, signal,
    })
  } catch { throw new PublicationProofError('unavailable') }
  if (!response.ok) throw new PublicationProofError('unavailable')
  check(response.headers.get('content-type')?.split(';')[0].trim().toLowerCase() === 'application/json' && response.body)
  const reader = response.body.getReader(), decoder = new TextDecoder('utf-8', { fatal: true })
  let size = 0, json = ''
  try {
    for (;;) {
      const { value, done } = await reader.read()
      if (done) break
      size += value.length
      check(size <= maxBytes)
      json += decoder.decode(value, { stream: true })
    }
    return json + decoder.decode()
  } catch (error) {
    await reader.cancel().catch(() => {})
    if (error instanceof PublicationProofError) throw error
    throw new PublicationProofError('unavailable')
  } finally { reader.releaseLock() }
}

function jsonRecord(json: string): Record<string, unknown> {
  try { return record(JSON.parse(json)) }
  catch { throw new PublicationProofError('invalid') }
}

function locateKey(manifest: Record<string, unknown>, id: string): Record<string, unknown> {
  check(manifest.version === 3 && Array.isArray(manifest.keys) && manifest.keys.length <= 64)
  for (const value of manifest.keys) {
    const key = record(value)
    if (validId(key.keyId) && key.keyId === id && key.algorithm === algorithm) {
      return key
    }
  }
  throw new PublicationProofError('invalid')
}

export async function verifyCurrentPublication(article: Article, origin: string, signal: AbortSignal): Promise<void> {
  const rights = article.rights
  if (!origin.startsWith('https://') || !rights?.enabled || !rights.proofBindingEnabled) {
    throw new PublicationProofError('unavailable')
  }
  const proofUrl = dailyPublicationProofPath(article)
  const first = await readJson(proofUrl, 32_768, signal)
  const proof = jsonRecord(first)
  check(
    proof.articleId === article.id &&
    String(proof.publicationId) === String(article.publication) &&
    String(proof.revision) === String(article.revision) &&
    proof.publicationNo === article.publicationNo &&
    validId(proof.keyId) &&
    validHex96(proof.contentSha384) &&
    validHex96(proof.policySha384) &&
    typeof proof.signatureHex === 'string',
  )

  const canonicalVersion: 3 | 4 = proof.canonicalVersion === 3 ? 3 : 4
  const { content, policy, backdropSha384 } = await articlePublicationDigests(article, canonicalVersion)
  check(content === proof.contentSha384 && policy === proof.policySha384)
  if (canonicalVersion === 4) {
    const proofBackdrop = typeof proof.backdropSha384 === 'string' ? proof.backdropSha384 : ''
    check(proofBackdrop === backdropSha384)
  }

  const keysManifest = jsonRecord(await readJson(keysPath, 262_144, signal))
  const key = locateKey(keysManifest, proof.keyId)
  check(validHex96(key.spkiSha384) && !key.compromisedAtUtc)
  const spkiBytes = fromBase64Url(key.publicKey)
  check(await sha384Hex(spkiBytes) === key.spkiSha384)
  const pq = await loadPqCrypto()
  const rawPk = pq.parseMlDsa65Spki(spkiBytes)
  check(rawPk !== null)

  const receiptPayload = encoder.encode(
    canonicalVersion === 4
      ? `fsusblog:publication-proof:v4|${origin}|${article.id}|${article.publication}|${article.revision}|${article.publicationNo}|${content}|${policy}|${backdropSha384}`
      : `fsusblog:publication-proof:v3|${origin}|${article.id}|${article.publication}|${article.revision}|${article.publicationNo}|${content}|${policy}`,
  )
  const signature = fromHex(proof.signatureHex)
  const verified = await pq.mlDsa65Verify(rawPk, receiptPayload, signature, canonicalVersion === 4 ? proofContextV4 : proofContextV3)
  check(verified)

  // Re-verify publication proof did not change mid-flight
  check(await readJson(proofUrl, 32_768, signal) === first)
}
