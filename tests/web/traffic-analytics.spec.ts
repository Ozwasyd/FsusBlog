import assert from 'node:assert/strict'
import { expect, test } from '@playwright/test'
import { decodeFrame } from '../../web/contracts/aeds'
import { PodReader } from '../../web/contracts/binary'
import { FrameType } from '../../web/contracts/wire-constants.generated'
import { TRAFFIC_REGION_SUBDIVISIONS } from '../../web/src/views/trafficRegionCodes'
import workspaceLocales from '../../web/src/workspace-locales.json' with { type: 'json' }

const EXPECTED_CHINA_SUBDIVISIONS = [
  'CN-AH', 'CN-BJ', 'CN-CQ', 'CN-FJ', 'CN-GD', 'CN-GS', 'CN-GX', 'CN-GZ',
  'CN-HA', 'CN-HB', 'CN-HE', 'CN-HI', 'CN-HK', 'CN-HL', 'CN-HN', 'CN-JL',
  'CN-JS', 'CN-JX', 'CN-LN', 'CN-MO', 'CN-NM', 'CN-NX', 'CN-QH', 'CN-SC',
  'CN-SD', 'CN-SH', 'CN-SN', 'CN-SX', 'CN-TJ', 'CN-TW', 'CN-XJ', 'CN-XZ',
  'CN-YN', 'CN-ZJ',
] as const

test('all 31 mainland China provinces plus HK/MO/TW have localized zh-CN and en traffic labels', () => {
  const zh = workspaceLocales['zh-CN'] as Record<string, string>
  const en = workspaceLocales.en as Record<string, string>

  for (const code of EXPECTED_CHINA_SUBDIVISIONS) {
    const key = TRAFFIC_REGION_SUBDIVISIONS[code]
    assert.ok(key, `Missing TRAFFIC_REGION_SUBDIVISIONS mapping for ${code}`)
    const zhLabel = zh[key]
    const enLabel = en[key]
    assert.ok(zhLabel && zhLabel !== code && zhLabel !== key, `Missing zh-CN label for ${code} (${key})`)
    assert.ok(enLabel && enLabel !== code && enLabel !== key, `Missing en label for ${code} (${key})`)
  }
  assert.equal(Object.keys(TRAFFIC_REGION_SUBDIVISIONS).length, EXPECTED_CHINA_SUBDIVISIONS.length)
})

test('SPA article click fires public traffic pageview beacon immediately without pulling admin chunks', async ({ browser, baseURL }) => {
  test.skip(!baseURL, 'Requires live fsusblog-server baseURL')

  const context = await browser.newContext({
    baseURL,
    userAgent: 'Mozilla/5.0 (Macintosh; Intel Mac OS X 10_15_7) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/131.0.0.0 Safari/537.36',
  })
  try {
    const page = await context.newPage()
    const loadedScripts: string[] = []
    page.on('request', req => {
      if (req.resourceType() === 'script' || /\.m?js$/.test(new URL(req.url()).pathname)) {
        loadedScripts.push(new URL(req.url()).pathname)
      }
    })

    await page.goto('/', { waitUntil: 'domcontentloaded' })
    const firstArticleLink = page.locator('article h2 a[href^="/article/"]').first()
    await expect(firstArticleLink).toBeVisible()
    const href = await firstArticleLink.getAttribute('href')
    assert.ok(href && /^\/article\/\d+$/.test(href), `Unexpected article link href: ${href}`)

    // Public landing must never eagerly fetch admin traffic/wire chunks.
    assert.ok(
      !loadedScripts.some(p => /admin-site-traffic|wire-records-admin|admin-identity/i.test(p)),
      `Unexpected admin chunk loaded on public homepage: ${loadedScripts.join(', ')}`,
    )

    const beaconPromise = page.waitForResponse(
      res => new URL(res.url()).pathname === '/api/v2/public/traffic/pageview.aeds',
      { timeout: 10_000 },
    )
    await firstArticleLink.click()
    await page.waitForURL(`**${href}`)

    const beaconResp = await beaconPromise
    assert.equal(beaconResp.status(), 204)
    const body = beaconResp.request().postDataBuffer()
    assert.ok(body && body.length > 16, 'Expected non-empty AEDS PublicTrafficPageview request body')
    const decoded = decodeFrame(new Uint8Array(body), FrameType.PublicTrafficPageview)
    const reader = new PodReader(decoded.payload)
    const reportedPath = reader.text(128)
    reader.finish()
    assert.equal(reportedPath, href)
  } finally {
    await context.close()
  }
})
