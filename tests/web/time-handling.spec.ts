import assert from 'node:assert/strict'
import { expect, test } from '@playwright/test'
import { decodeMediaItems, mediaDate } from '../../web/contracts/private-media'
import { WireLayouts } from '../../web/contracts/wire.generated'
import {
  formatLocalDateTimeInput,
  formatLocalIsoDate,
  formatSeriesLabel,
  parseLocalDateTimeInput,
  toUtcIsoString,
} from '../../web/src/dateFormatCache'

function buildPrivateMediaPayload(version: number, createdAtField: bigint): Uint8Array {
  const nameBytes = new TextEncoder().encode('sample.png')
  // version(4) + hasMore(1) + count(4) + uuid(16) + format(4) + length(4) + width(4) + height(4) + ts(8) + nameLen(4) + name
  const buf = new ArrayBuffer(4 + 1 + 4 + 16 + 4 + 4 + 4 + 4 + 8 + 4 + nameBytes.length)
  const view = new DataView(buf)
  const out = new Uint8Array(buf)
  let off = 0
  view.setInt32(off, version, true); off += 4
  out[off++] = 0
  view.setInt32(off, 1, true); off += 4
  out[off] = 0x11; off += 16
  view.setInt32(off, 1, true); off += 4
  view.setInt32(off, 128, true); off += 4
  view.setInt32(off, 16, true); off += 4
  view.setInt32(off, 16, true); off += 4
  view.setBigInt64(off, createdAtField, true); off += 8
  view.setInt32(off, nameBytes.length, true); off += 4
  out.set(nameBytes, off)
  return out
}

test('PrivateMediaItems v2 decodes UTC Unix ms and rejects legacy .NET ticks', () => {
  assert.equal(WireLayouts.PrivateMediaVersion, 2)
  const sampleMs = Date.UTC(2026, 11, 13, 8, 30, 15, 0)
  const decoded = decodeMediaItems(buildPrivateMediaPayload(2, BigInt(sampleMs)))
  assert.equal(decoded.items.length, 1)
  assert.equal(decoded.items[0].createdAtMs, sampleMs)
  assert.equal(mediaDate(decoded.items[0].createdAtMs).toISOString(), '2026-12-13T08:30:15.000Z')

  // Legacy .NET 100ns ticks fail closed under v2 bounds check
  const legacyTicks = BigInt(sampleMs) * 10000n + 621355968000000000n
  assert.throws(() => decodeMediaItems(buildPrivateMediaPayload(2, legacyTicks)))
  // Old version 1 payload fails closed
  assert.throws(() => decodeMediaItems(buildPrivateMediaPayload(1, BigInt(sampleMs))))
})

test('local date/datetime helpers round-trip cleanly and reject invalid calendar dates', () => {
  const sampleMs = Date.UTC(2027, 5, 15, 14, 22, 33, 0)
  const input = formatLocalDateTimeInput(sampleMs)
  assert.match(input, /^\d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2}$/)
  assert.equal(parseLocalDateTimeInput(input), BigInt(sampleMs))
  assert.equal(toUtcIsoString(sampleMs), '2027-06-15T14:22:33.000Z')
  assert.match(formatLocalIsoDate(sampleMs), /^\d{4}-\d{2}-\d{2}$/)

  // Invalid calendar dates (Feb 30, month 13, empty) must return 0n
  assert.equal(parseLocalDateTimeInput('2026-02-30T10:00:00'), 0n)
  assert.equal(parseLocalDateTimeInput('2026-13-01T10:00:00'), 0n)
  assert.equal(parseLocalDateTimeInput(''), 0n)

  // Traffic series labels explicitly carry UTC for both hourly and daily views
  assert.equal(formatSeriesLabel('2026-12-13T07:00Z'), '12-13 07:00 UTC')
  assert.equal(formatSeriesLabel('2026-12-13'), '2026-12-13 UTC')
  assert.equal(formatSeriesLabel('2026-12-13', true), '12-13')
})

test('public home, article, and archive render consistent browser-local dates while preserving UTC datetime', async ({ browser, baseURL }) => {
  test.skip(!baseURL, 'Requires live fsusblog-server baseURL')

  const inspectInTimezone = async (timezoneId: string) => {
    const context = await browser.newContext({ baseURL, timezoneId })
    try {
      const page = await context.newPage()
      await page.goto('/', { waitUntil: 'networkidle' })
      const firstCard = page.locator('article').first()
      await expect(firstCard).toBeVisible()
      const listTime = firstCard.locator('time').first()
      const listDatetime = await listTime.getAttribute('datetime')
      const listText = (await listTime.textContent())?.trim() ?? ''
      assert.ok(listDatetime && listDatetime.endsWith('Z'), `Expected UTC ISO datetime on home listing, got ${listDatetime}`)
      assert.match(listText, /^\d{4}-\d{2}-\d{2}$/)

      const href = await firstCard.locator('h2 a').first().getAttribute('href')
      assert.ok(href && href.startsWith('/article/'), `Expected article link, got ${href}`)

      await page.goto(href, { waitUntil: 'networkidle' })
      const articleTime = page.locator('[data-article-taxonomy] time, .article-taxonomy time').first()
      await expect(articleTime).toBeVisible()
      const articleDatetime = await articleTime.getAttribute('datetime')
      const articleText = (await articleTime.textContent())?.trim() ?? ''
      assert.ok(articleDatetime && articleDatetime.endsWith('Z'), `Expected UTC ISO datetime on article detail, got ${articleDatetime}`)
      assert.equal(
        Math.floor(Date.parse(articleDatetime) / 1000),
        Math.floor(Date.parse(listDatetime) / 1000),
        'Article detail datetime must match exact UTC second from home listing',
      )
      assert.equal(articleText, listText, 'Article detail displayed local date must match home listing')

      // Archive timeline must group the same article under the same browser-local calendar date
      await page.goto('/archive', { waitUntil: 'networkidle' })
      const archiveLink = page.locator(`.archive-timeline a[href="${href}"]`).first()
      await expect(archiveLink).toBeVisible()
      const archiveTime = archiveLink.locator('time').first()
      const archiveDatetime = await archiveTime.getAttribute('datetime')
      const archiveDay = (await archiveTime.textContent())?.trim() ?? ''
      assert.ok(archiveDatetime && archiveDatetime.endsWith('Z'), 'Archive datetime must remain UTC ISO')
      const archiveLocalExpectedDay = await page.evaluate((iso) => {
        const d = new Date(iso)
        return String(d.getDate()).padStart(2, '0')
      }, archiveDatetime)
      assert.equal(archiveDay, archiveLocalExpectedDay, 'Archive day must match browser-local day')

      return { datetime: listDatetime, displayedDate: listText }
    } finally {
      await context.close()
    }
  }

  // Pacific/Kiritimati (UTC+14) and Pacific/Pago_Pago (UTC-11) are 25h apart, so every UTC instant
  // lands on different calendar dates in the two browser contexts.
  const east = await inspectInTimezone('Pacific/Kiritimati')
  const west = await inspectInTimezone('Pacific/Pago_Pago')
  assert.equal(east.datetime, west.datetime, 'Underlying UTC datetime attribute must be identical across timezones')
  assert.notEqual(east.displayedDate, west.displayedDate, 'Displayed human-readable calendar date must reflect browser local timezone')
})
