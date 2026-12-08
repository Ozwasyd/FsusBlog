import assert from 'node:assert/strict'
import { createHash } from 'node:crypto'
import { test } from '@playwright/test'
import { decodeFrame, encodeFrame, ProtocolError } from '../../web/contracts/aeds'
import { PodWriter } from '../../web/contracts/binary'
import {
  buildSiteTrafficCsv, decodeAdminSiteTraffic, decodeAdminSiteTrafficArticleDetail,
} from '../../web/contracts/admin-site-traffic'
import { FrameType, WireHeader, WireHeaders, WireLayouts, WireRoutes } from '../../web/contracts/wire.generated'
import { fetchWideSearchManifest } from '../../web/src/wideSearchWire'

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

test('Site traffic analytics POD decoders and CSV export neutralize formulas and enforce bounds', () => {
  const w = new PodWriter()
  w.bool(true).bool(true).i32(1).bool(false).i32(180).i32(14)
  // 11 KPIs
  w.i64(120n).i64(100n).i64(64n).i64(50n).i64(9n).i64(33n).i64(25n).i64(18n).i64(14n).i64(7n).i64(5n)
  // 1 series point
  w.i32(1).text('2026-12-07', 20).i64(120n).i64(64n).i64(100n).i64(33n)
  // 1 region
  w.i32(1).text('CN-SH', 7).i64(90n)
  // 1 path with formula-like article title to test CSV sanitization
  w.i32(1).text('/article/1', 128).i32(1).text('=HYPERLINK("bad")', 256).i64(60n).i64(33n)
  // 1 channel
  w.i32(1).i32(1).i64(40n)
  // 1 referrer
  w.i32(1).i32(1).text('google.com', 128).i64(40n)
  // 1 device
  w.i32(1).i32(0).i64(80n)
  // 2 browsers (human + bot)
  w.i32(2).i32(1).bool(false).i64(80n).i32(5).bool(true).i64(18n)
  // 4 dwell buckets
  w.i64(5n).i64(10n).i64(12n).i64(6n)

  const snap = decodeAdminSiteTraffic(w.finish())
  assert.equal(snap.window, '7d')
  assert.equal(snap.totalViews, 120)
  assert.equal(snap.totalUniqueVisitors, 64)
  assert.equal(snap.topPaths[0]?.title, '=HYPERLINK("bad")')
  assert.equal(snap.dwell.from60To180s, 12)

  const csv = buildSiteTrafficCsv(snap)
  assert.ok(csv.startsWith('\uFEFFsection,key,label,value,secondary,tertiary\r\n'))
  assert.ok(csv.includes("'=HYPERLINK("))

  // Article drill-down decoder (including verbatim per-article regions)
  const aw = new PodWriter()
  aw.i32(1).text('Test Article', 256).i32(0).i64(128n).i64(60n).i64(33n)
  aw.i64(5n).i64(10n).i64(12n).i64(6n)
  aw.i32(1).text('2026-12-07T12:00Z', 20).i64(8n)
  for (let h = 0; h < 24; h++) aw.i64(BigInt(h === 12 ? 8 : 0))
  aw.bool(true).i32(2).text('CN-SH', 7).i64(14n).text('SG', 7).i64(1n)
  const detail = decodeAdminSiteTrafficArticleDetail(aw.finish())
  assert.equal(detail.articleId, 1)
  assert.equal(detail.window, '24h')
  assert.equal(detail.points[0]?.reads, 8)
  assert.equal(detail.hourOfDay[12], 8)
  assert.equal(detail.regionsConfigured, true)
  assert.deepEqual(detail.regions, [
    { region: 'CN-SH', views: 14 },
    { region: 'SG', views: 1 },
  ])

  const badAw = new PodWriter()
  badAw.i32(1).text('Test Article', 256).i32(0).i64(0n).i64(0n).i64(0n)
  badAw.i64(0n).i64(0n).i64(0n).i64(0n)
  badAw.i32(0)
  for (let h = 0; h < 24; h++) badAw.i64(0n)
  badAw.bool(false).i32(1).text('US', 7).i64(1n)
  assert.throws(() => decodeAdminSiteTrafficArticleDetail(badAw.finish()), ProtocolError)
})
