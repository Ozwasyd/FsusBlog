import assert from 'node:assert/strict'
import { createHash } from 'node:crypto'
import { test } from '@playwright/test'
import { decodeFrame, encodeFrame, ProtocolError } from '../../web/src/Contracts/aeds'
import { FrameType, WireHeader, WireHeaders, WireLayouts, WireRoutes } from '../../web/src/Contracts/wire.generated'
import { fetchWideSearchManifest } from '../../web/src/Web/src/wideSearchWire'

function referenceCrc16(payload: Uint8Array): number {
  let crc = 0xffff
  for (const byte of payload) {
    crc ^= byte
    for (let bit = 0; bit < 8; bit++) crc = (crc >>> 1) ^ ((crc & 1) ? 0xa001 : 0)
  }
  return crc
}

test('AEDS frame CRC covers unaligned slices and every trailing byte', () => {
  const storage = new Uint8Array(4104)
  let seed = 1
  for (let i = 0; i < storage.length; i++) {
    seed = (Math.imul(seed, 1664525) + 1013904223) >>> 0
    storage[i] = seed >>> 24
  }
  for (const length of [...Array.from({ length: 33 }, (_, n) => n), 255, 256, 257, 1479, 4096]) {
    for (let offset = 0; offset < 8; offset++) {
      const payload = storage.subarray(offset, offset + length)
      const frame = encodeFrame(FrameType.ArticleDetail, payload)
      assert.equal(new DataView(frame.buffer).getUint16(WireHeader.CrcOffset, true), referenceCrc16(payload))
      const carrier = new Uint8Array(frame.length + 7)
      carrier.set(frame, offset)
      const view = carrier.subarray(offset, offset + frame.length)
      assert.deepEqual(decodeFrame(view, FrameType.ArticleDetail).payload, payload)
      if (length > 0) {
        view[view.length - 1] ^= 1
        assert.throws(() => decodeFrame(view, FrameType.ArticleDetail), ProtocolError)
      }
    }
  }
})

test('Wide search manifests verify the native digest domain', async () => {
  const entry = WireLayouts.SearchWideManifestHeaderSize
  const payload = new Uint8Array(entry + WireLayouts.SearchWideManifestPageRecordSize)
  const view = new DataView(payload.buffer)
  const pageLength = WireLayouts.SearchPackagePayloadOffset + WireLayouts.SearchShardHeaderSize +
    WireLayouts.SearchDocumentRecordSize
  view.setInt32(0, WireLayouts.SearchWideManifestVersion, true)
  view.setBigInt64(4, 7n, true)
  view.setInt32(12, 1, true)
  view.setInt32(16, 1, true)
  view.setBigInt64(20, BigInt(pageLength), true)
  view.setInt32(entry, 1, true)
  view.setInt32(entry + 4, 1, true)
  view.setInt32(entry + 8, 5, true)
  view.setInt32(entry + 12, 5, true)
  view.setInt32(entry + 24, pageLength, true)
  payload.fill(0x5a, entry + 28)

  const digestFor = (domain: string) => createHash('sha256')
    .update(domain, 'ascii')
    .update(payload.subarray(12, 28))
    .update(payload.subarray(entry))
    .digest()
  const domain = 'public-search-fspk-manifest-v1'
  const nativeDigest = digestFor(domain)
  let digest = nativeDigest
  const originalFetch = globalThis.fetch
  globalThis.fetch = async url => {
    assert.equal(url, WireRoutes.PublicSearchWideManifest)
    payload.set(digest, 28)
    return new Response(encodeFrame(FrameType.PublicSearchWideManifest, payload), {
      headers: {
        'Cache-Control': 'no-store',
        'Content-Type': 'application/octet-stream',
        [WireHeaders.SearchIndexGeneration]: '7',
        [WireHeaders.SearchCorpusDigest]: digest.toString('hex'),
        [WireHeaders.SearchIndexPages]: '1',
      },
    })
  }
  try {
    const manifest = await fetchWideSearchManifest()
    assert.equal(manifest.digest, nativeDigest.toString('hex'))
    assert.equal(manifest.pages[0].firstArticleId, 5)
    // The alternative digest matches the header and the frame CRC, but changes the preimage.
    digest = digestFor(domain + '\0')
    await assert.rejects(fetchWideSearchManifest(), error =>
      error instanceof ProtocolError && error.message === 'Invalid wide search manifest digest')
  } finally {
    globalThis.fetch = originalFetch
  }
})
