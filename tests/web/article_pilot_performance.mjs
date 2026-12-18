import assert from 'node:assert/strict'
import { readFile, writeFile } from 'node:fs/promises'
import { createRequire } from 'node:module'
import { join } from 'node:path'

const requireWeb = createRequire(new URL('../../web/package.json', import.meta.url))
const { chromium, expect } = requireWeb('@playwright/test')
const chunks = []
for await (const chunk of process.stdin) chunks.push(chunk)
const job = JSON.parse(Buffer.concat(chunks).toString())
const url = `${job.origin}/article/${job.article}`
const manifest = job.pilot && JSON.parse(await readFile(join(job.dist, 'sfc/public-article/manifest.json'), 'utf8'))
const browser = await chromium.launch({
  executablePath: process.env.FSUS_BROWSER_EXECUTABLE || undefined,
  args: ['--no-sandbox', '--disable-dev-shm-usage'],
})
const layouts = [
  ['desktop-light', 1280, 800, 'light', false],
  ['desktop-dark', 1280, 800, 'dark', false],
  ['mobile-light', 390, 844, 'light', true],
  ['mobile-dark', 390, 844, 'dark', true],
]
const profiles = job.throttled ? ['loopback', '4mbps-40ms'] : ['loopback']
const rows = []
const file = `${job.cover ? 'cover' : 'plain'}-${job.pair}-${job.trial}-${job.limb}-${job.label}`

async function fresh([layout, width, height, colorScheme, mobile], profile, signedIn, run, extraContext = {}) {
  const ctx = await browser.newContext({ viewport: { width, height }, isMobile: mobile, hasTouch: mobile, colorScheme, locale: 'zh-CN', ...extraContext })
  try {
    if (signedIn) await ctx.addCookies(job.cookies.map(([name, value]) => ({ name, value, url: job.origin, httpOnly: true })))
    await ctx.addInitScript(() => {
      performance.setResourceTimingBufferSize(500)
      window.pilotLcp = []
      new PerformanceObserver(list => {
        for (const entry of list.getEntries()) {
          const el = entry.element
          window.pilotLcp.push({
            time: entry.startTime, renderTime: entry.renderTime, loadTime: entry.loadTime, size: entry.size,
            url: entry.url || null,
            element: el ? { tag: el.localName, id: el.id, class: el.getAttribute('class'), text: el.textContent?.trim().slice(0, 80) } : null,
          })
        }
      }).observe({ type: 'largest-contentful-paint', buffered: true })
    })
    const page = await ctx.newPage()
    if (profile !== 'loopback') {
      const cdp = await ctx.newCDPSession(page)
      await cdp.send('Network.enable')
      await cdp.send('Network.emulateNetworkConditions', {
        offline: false, latency: 40, downloadThroughput: 500_000, uploadThroughput: 500_000,
      })
    }
    const requests = []
    const errors = []
    page.on('request', request => requests.push({ url: request.url(), type: request.resourceType() }))
    page.on('pageerror', error => errors.push(error.message))
    await run(page, requests, mobile)
    assert.deepEqual(errors, [], `${layout} ${profile}`)
  } finally {
    await ctx.close()
  }
}

async function open(page, hash = '', comment = '#comment-321') {
  const response = await page.goto(url + hash, { waitUntil: 'domcontentloaded' })
  assert.equal(response.status(), 200)
  if (job.pilot) {
    const html = await response.text()
    assert.ok(html.includes('/' + manifest.enhancement))
    assert.ok(!html.includes('modulepreload') && !html.includes('vue-vendor'))
  }
  await expect(page.locator('h1')).toHaveText(job.title)
  await expect(page.locator(comment)).toBeVisible()
}

function assertReadingScripts(requests) {
  if (!job.pilot) return
  const scripts = requests.filter(({ url, type }) => type === 'script' || /\.m?js$/.test(new URL(url).pathname))
  assert.deepEqual(scripts.map(({ url }) => new URL(url).pathname), ['/' + manifest.enhancement])
}

async function paint(page) {
  await page.evaluate(() => document.fonts.ready)
  await page.waitForTimeout(250)
  return page.evaluate(() => {
    const nav = performance.getEntriesByType('navigation')[0]
    const rows = performance.getEntriesByType('resource').map(entry => ({
      url: entry.name, initiator: entry.initiatorType, start: entry.startTime, request: entry.requestStart,
      response: entry.responseStart, end: entry.responseEnd, transfer: entry.transferSize,
    }))
    const bounds = selector => [...document.querySelectorAll(selector)].filter(el => el.getBoundingClientRect().width)
      .map(el => ({ text: el.textContent.trim(), ...el.getBoundingClientRect().toJSON() }))
    return {
      navigation: { request: nav.requestStart, ttfb: nav.responseStart, end: nav.responseEnd },
      lcp: window.pilotLcp.at(-1) ?? null, candidates: window.pilotLcp, resources: rows,
      jsNetworkBytes: rows.filter(row => /\.m?js$/.test(new URL(row.url).pathname)).reduce((sum, row) => sum + row.transfer, 0),
      heading: bounds('h1')[0], actions: bounds('.public-initial-actions button, .public-initial-actions a'),
      cover: bounds('.article-cover')[0] ?? null,
    }
  })
}

async function read(layout, profile) {
  await fresh(layout, profile, false, async (page, requests) => {
    await open(page)
    if (job.cover) {
      const image = page.locator('.article-cover')
      await expect(image).toBeVisible()
      assert.equal(await image.evaluate(el => el.decode().then(() => new URL(el.currentSrc).pathname)), job.cover)
      assert.equal(requests.filter(request => new URL(request.url).pathname === job.cover).length, 1)
    } else {
      assert.equal(requests.filter(request => new URL(request.url).pathname.startsWith('/public-media/')).length, 0)
    }
    const timings = await paint(page)
    assert.ok(timings.lcp?.time > 0)
    assertReadingScripts(requests)
    const full = { scenario: 'read', layout: layout[0], profile, ...timings }
    rows.push(full)
    if (job.trial === 0 && job.pair !== 'calibration' && profile === 'loopback') {
      await page.screenshot({ path: join(job.output, `${file}-${layout[0]}.png`) })
    }
  })
}

async function edit(layout, profile, intent) {
  await fresh(layout, profile, true, async (page, requests, mobile) => {
    await open(page)
    const field = page.locator('.public-comment-composer textarea')
    const button = job.pilot ? page.locator('[data-comment-write]') : field
    await expect(button).toBeVisible()
    await button.scrollIntoViewIfNeeded()
    assertReadingScripts(requests)
    await button.evaluate(el => {
      el.addEventListener('click', () => {
        window.pilotClick = performance.now()
        const ready = () => {
          const field = document.querySelector('.public-comment-composer textarea')
          if (!field || field.disabled || field.readOnly || field !== document.activeElement) return
          window.pilotReady = performance.now()
          observer.disconnect()
          document.removeEventListener('focusin', ready)
        }
        const observer = new MutationObserver(ready)
        observer.observe(document.body, { subtree: true, childList: true, attributes: true })
        document.addEventListener('focusin', ready)
        ready()
      }, { once: true, capture: true })
    })
    if (intent === 'hover' || intent === 'focus') {
      if (intent === 'hover') await button.hover()
      else await button.focus()
      await page.waitForTimeout(250)
      if (job.pilot) assert.equal(await field.count(), 0)
    }
    if (intent === 'focus') await page.keyboard.press('Enter')
    else if (mobile) await button.tap()
    else await button.click()
    try {
      await expect(field).toBeEditable({ timeout: 15_000 })
      await expect(field).toBeFocused({ timeout: 2000 })
    } catch (error) {
      if (job.optimized) throw error
      rows.push({ scenario: 'edit', layout: layout[0], profile, intent, clickToEditableMs: null,
        focusedElement: await page.evaluate(() => document.activeElement?.outerHTML.slice(0, 160) ?? null) })
      return
    }
    await expect(field).toHaveAccessibleName(/\S/)
    await field.fill('Pilot timing fixture')
    await expect(field).toHaveValue('Pilot timing fixture')
    const elapsed = await page.evaluate(() => window.pilotReady - window.pilotClick)
    assert.ok(Number.isFinite(elapsed) && elapsed >= 0)
    if (job.pilot) {
      const modules = requests.filter(request => new URL(request.url).pathname === '/' + manifest.deferred.script)
      assert.equal(modules.length, 1)
      assert.equal(await page.locator('[data-comment-editor][data-v-app]').count(), 1)
      assert.equal(await page.locator('[data-fsus-article-pilot][data-v-app], main[data-v-app], article[data-v-app]').count(), 0)
    }
    const moduleLeadMs = !job.pilot ? null : await page.evaluate(path => {
      const requested = performance.getEntriesByType('resource').find(entry => new URL(entry.name).pathname === '/' + path)
      return requested ? window.pilotClick - requested.startTime : null
    }, manifest.deferred.script)
    if (job.optimized && (intent === 'hover' || intent === 'focus')) assert.ok(moduleLeadMs > 0)
    rows.push({ scenario: 'edit', layout: layout[0], profile, intent, clickToEditableMs: elapsed, moduleLeadMs })
  })
}

try {
  for (const profile of profiles) {
    for (const layout of layouts) {
      if (!job.editorOnly) await read(layout, profile)
      if (job.pair === 'calibration' || job.cover || job.readOnly) continue
      await edit(layout, profile, 'click')
      if (job.pilot && !layout[4]) {
        await edit(layout, profile, 'hover')
        await edit(layout, profile, 'focus')
      }
    }
  }
  if (job.proof) {
    const humanDesktopUa = 'Mozilla/5.0 (Macintosh; Intel Mac OS X 10_15_7) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/131.0.0.0 Safari/537.36'
    await fresh(layouts[0], 'loopback', false, async (page, requests) => {
      const proof = page.waitForResponse(res => res.url().endsWith('/read/submit.aeds'), { timeout: 18_000 })
      await open(page)
      assert.equal((await proof).status(), 200)
      assertReadingScripts(requests)
    }, { userAgent: humanDesktopUa })
    await fresh(layouts[0], 'loopback', false, async (page, requests) => {
      await open(page, '#comment-400', '#comment-400')
      await expect(page.locator('#comment-400')).toBeFocused()
      await page.locator('#article-comments-title').scrollIntoViewIfNeeded()
      await page.waitForTimeout(150)
      assertReadingScripts(requests)
    })
  }
  await writeFile(join(job.output, file + '.json'), JSON.stringify({
    label: job.label, revision: job.revision, trial: job.trial, pair: job.pair, limb: job.limb,
    cover: Boolean(job.cover), browser: browser.version(), rows,
  }, null, 2) + '\n')
  console.log(file, rows.map(row => row.scenario === 'read'
    ? [row.layout, row.profile, row.lcp.element?.tag, row.lcp.url ? new URL(row.lcp.url).pathname : null,
      Math.round(row.lcp.time), Math.round(row.navigation.ttfb)]
    : [row.layout, row.profile, row.intent, row.clickToEditableMs === null ? 'no focused input' : Math.round(row.clickToEditableMs)]))
} finally {
  await browser.close()
}
