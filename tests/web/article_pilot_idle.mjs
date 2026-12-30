import assert from 'node:assert/strict'
import { readFile, writeFile } from 'node:fs/promises'
import { createRequire } from 'node:module'
import { join } from 'node:path'

const requireWeb = createRequire(new URL('../../web/package.json', import.meta.url))
const { chromium, expect } = requireWeb('@playwright/test')
const chunks = []
for await (const chunk of process.stdin) chunks.push(chunk)
const job = JSON.parse(Buffer.concat(chunks).toString())
assert.ok(job.pilot, 'Idle measurements compare the two pilot variants')
const manifest = JSON.parse(await readFile(join(job.dist, 'sfc/public-article/manifest.json'), 'utf8'))
const editor = '/' + manifest.deferred.script
const url = job.origin + '/article/' + job.article
const rows = []
const browser = await chromium.launch({ executablePath: process.env.FSUS_BROWSER_EXECUTABLE || undefined,
  args: ['--no-sandbox', '--disable-dev-shm-usage'] })
const layouts = [['desktop-light', 1280, 800, false, 'light'], ['mobile-light', 390, 844, true, 'light'],
  ['mobile-dark', 390, 844, true, 'dark']]
const slow = '4mbps-40ms'
const mobileOnly = process.env.FSUS_ARTICLE_IDLE_MOBILE_ONLY === '1'
const profiles = mobileOnly ? [slow] : job.throttled ? ['loopback', slow] : ['loopback']
const loading = '[data-comment-editor-loading]'
const editHost = '[data-comment-editor]'
const field = '.public-comment-composer textarea'
const target = '#comment-400'
const mark = 'fsus-article-reading-ready'
const readyAssets = 'fsus-article-editor-assets-ready'

async function fresh(layout, profile, scenario, run, { saved = false, reduced = false, hidden = false } = {}) {
  const [name, width, height, mobile, colorScheme] = layout
  const ctx = await browser.newContext({ viewport: { width, height }, isMobile: mobile, hasTouch: mobile, colorScheme,
    locale: 'zh-CN', reducedMotion: reduced ? 'reduce' : 'no-preference' })
  if (scenario !== 'read' && scenario !== 'permalink') {
    await ctx.addCookies(job.cookies.map(([key, value]) => ({ name: key, value, url: job.origin, httpOnly: true })))
  }
  await ctx.addInitScript(({ saved, hidden }) => {
    if (saved) Object.defineProperty(navigator, 'connection', { value: { saveData: true } })
    if (hidden) {
      window.fixtureVisibility = 'hidden'
      Object.defineProperty(document, 'visibilityState', { get: () => window.fixtureVisibility })
    }
    window.fixturePaint = []
    window.fixtureTasks = []
    new PerformanceObserver(list => {
      for (const entry of list.getEntries()) {
        window.fixturePaint.push({ at: entry.startTime, tag: entry.element?.localName, url: entry.url || null })
      }
    }).observe({ type: 'largest-contentful-paint', buffered: true })
    if (PerformanceObserver.supportedEntryTypes.includes('longtask')) {
      new PerformanceObserver(list => {
        for (const entry of list.getEntries()) window.fixtureTasks.push({ at: entry.startTime, duration: entry.duration })
      }).observe({ type: 'longtask', buffered: true })
    }
  }, { saved, hidden })
  try {
    const page = await ctx.newPage()
    if (profile === slow) {
      const cdp = await ctx.newCDPSession(page)
      await cdp.send('Network.enable')
      await cdp.send('Network.emulateNetworkConditions', {
        offline: false, latency: 40, downloadThroughput: 500_000, uploadThroughput: 500_000,
      })
      if (mobile) await cdp.send('Emulation.setCPUThrottlingRate', { rate: 4 })
    }
    const editorRequests = []
    const errors = []
    page.on('request', request => {
      if (new URL(request.url()).pathname === editor) editorRequests.push(request.url())
    })
    page.on('pageerror', error => errors.push(error.message))
    const guest = scenario === 'read' || scenario === 'permalink'
    const expected = job.guestEditorComparison ? !job.optimized || !guest : job.optimized
    await run(page, { expected, mobile, editorRequests, scenario })
    const trace = await page.evaluate(({ mark, editor }) => {
      const entries = performance.getEntriesByType('mark')
      const readingReady = entries.find(entry => entry.name === mark)?.startTime ?? null
      const assets = entries.filter(entry => entry.name === 'fsus-article-editor-assets-start')
        .map(entry => ({ at: entry.startTime, reason: entry.detail }))
      const assetReady = entries.find(entry => entry.name === 'fsus-article-editor-assets-ready')?.startTime ?? null
      const initialization = entries.find(entry => entry.name === 'fsus-article-editor-initialize')?.startTime ?? null
      const resources = performance.getEntriesByType('resource').map(resource => ({
        path: new URL(resource.name).pathname, start: resource.startTime, end: resource.responseEnd,
        bytes: resource.transferSize, initiator: resource.initiatorType,
      }))
      const js = resources.filter(entry => /\.m?js$/.test(entry.path))
      return {
        readingReady, assets, assetReady, initialization, lcp: window.fixturePaint.at(-1) ?? null,
        candidates: window.fixturePaint, longTasks: window.fixtureTasks, resources,
        click: window.fixtureClick ?? null, editable: window.fixtureEditable ?? null, feedback: window.fixtureFeedback ?? null,
        beforeReadyJs: js.filter(entry => readingReady === null || entry.start < readingReady).reduce((sum, entry) => sum + entry.bytes, 0),
        totalJs: js.reduce((sum, entry) => sum + entry.bytes, 0),
        editorStart: resources.find(entry => entry.path === editor)?.start ?? null,
      }
    }, { mark, editor })
    if (job.optimized && !['early', 'timeout', 'reduced', 'failed'].includes(scenario)) {
      for (const asset of trace.assets) assert.ok(trace.readingReady !== null && asset.at >= trace.readingReady, scenario)
      if (trace.editorStart !== null) assert.ok(trace.editorStart >= trace.readingReady, scenario)
      if (scenario === 'read' && job.cover) {
        const cover = trace.resources.find(resource => resource.path === job.cover)
        assert.ok(cover && trace.readingReady >= cover.end, 'The visible cover settled before reading was ready')
      }
    }
    if (job.optimized && ['early', 'during', 'reduced'].includes(scenario)) {
      assert.ok(trace.feedback !== null && trace.initialization > trace.feedback, 'Loading feedback preceded initialization')
    }
    assert.deepEqual(errors, [], [scenario, name])
    rows.push({ layout: name, profile, scenario, ...trace })
    if (scenario === 'early' || scenario === 'after') {
      assert.ok(trace.click !== null && trace.editable !== null, [scenario, name])
      console.log(job.label, name, profile, scenario, 'click-to-input', Math.round(trace.editable - trace.click))
    }
  } finally {
    await ctx.close()
  }
}

async function open(page, hash = '') {
  const response = await page.goto(url + hash, { waitUntil: 'domcontentloaded' })
  assert.equal(response.status(), 200)
  const html = await response.text()
  assert.ok(!html.includes('modulepreload') && !html.includes('src="' + editor))
  await expect(page.locator('h1')).toHaveText(job.title)
  if (hash) await expect(page.locator(hash)).toBeFocused()
  else await expect(page.locator('#comment-321')).toBeVisible()
}

async function markSeen(page, name) {
  await page.waitForFunction(name => performance.getEntriesByName(name).length > 0, name)
}

async function readyForInput(page) {
  const button = page.locator('[data-comment-write]')
  await expect(button).toBeVisible()
  await button.scrollIntoViewIfNeeded()
  await button.evaluate(element => element.addEventListener('click', () => {
    window.fixtureClick = performance.now()
    const live = document.querySelector('[data-comment-editor-loading]')
    if (live) {
      const feedback = new MutationObserver(() => {
        if (!live.textContent) return
        window.fixtureFeedback = performance.now()
        feedback.disconnect()
      })
      feedback.observe(live, { childList: true })
    }
    const record = () => {
      const target = document.querySelector('.public-comment-composer textarea')
      if (!target || target !== document.activeElement || target.disabled || target.readOnly) return
      window.fixtureEditable = performance.now()
      observer.disconnect()
      document.removeEventListener('focusin', record)
    }
    const observer = new MutationObserver(record)
    observer.observe(document.body, { subtree: true, childList: true, attributes: true })
    document.addEventListener('focusin', record)
    record()
  }, { once: true, capture: true }))
  return button
}

async function editable(page) {
  const input = page.locator(field)
  await expect(input).toBeEditable({ timeout: 10_000 })
  await expect(input).toBeFocused()
  await expect(input).toHaveAccessibleName(/\S/)
  await input.fill('Idle timing fixture')
  await expect(input).toHaveValue('Idle timing fixture')
  await expect(page.locator(editHost + '[data-v-app]')).toHaveCount(1)
  await expect(page.locator('main[data-v-app], article[data-v-app]')).toHaveCount(0)
}

async function hold(page, matcher, { first = false } = {}) {
  let release, seen
  const gate = new Promise(resolve => { release = resolve })
  const requested = new Promise(resolve => { seen = resolve })
  let intercepted = false
  await page.route(matcher, async route => {
    if (!first || !intercepted) {
      intercepted = true
      seen()
      await gate
    }
    await route.continue().catch(() => {})
  })
  return { release, requested }
}

async function holdLegacyNeighbors(page) {
  await page.addInitScript(() => {
    // Expose the older markup to the enhancement module before deferred scripts run.
    document.addEventListener('readystatechange', () => {
      document.querySelector('[data-fsus-article-neighbors-bootstrap]')?.remove()
    }, { once: true })
  })
  return hold(page, /\/related\.aeds\?/)
}

async function readOnly(page, { expected, editorRequests }, hash = '') {
  await open(page, hash)
  if (expected) await markSeen(page, readyAssets)
  await page.waitForTimeout(350)
  assert.equal(editorRequests.length, expected ? 1 : 0)
  if (expected) await expect(page.locator(loading)).toBeEmpty()
  await expect(page.locator(editHost + '[data-v-app]')).toHaveCount(0)
  if (expected) {
    assert.equal(await page.evaluate(() => performance.getEntriesByName('fsus-article-editor-initialize').length), 0)
    const assets = await page.evaluate(paths => performance.getEntriesByType('resource')
      .filter(entry => paths.includes(new URL(entry.name).pathname))
      .map(entry => ({ start: entry.startTime, end: entry.responseEnd })),
    [editor, ...manifest.deferred.styles.map(style => '/' + style)])
    assert.equal(assets.length, 1 + manifest.deferred.styles.length)
    assert.ok(assets.every((asset, index) => index === 0 || asset.start >= assets[index - 1].end),
      'Idle editor requests should not overlap')
    for (const style of manifest.deferred.styles) {
      await expect(page.locator('link[rel="stylesheet"][href="/' + style + '"]')).toHaveCount(0)
    }
  }
  if (hash) await expect(page.locator(hash)).toBeFocused()
}

async function activation(page, { expected, mobile, editorRequests }, early) {
  const delayed = early ? await holdLegacyNeighbors(page) : null
  try {
    await open(page)
    if (early) {
      await delayed.requested
      assert.equal(editorRequests.length, 0)
    } else if (expected) {
      await markSeen(page, readyAssets)
      await expect(page.locator(loading)).toBeEmpty()
    }
    const button = await readyForInput(page)
    if (mobile) await button.tap()
    else await button.click()
    await editable(page)
    if (early) {
      assert.equal(await page.evaluate(mark => performance.getEntriesByName(mark).length, mark), 0)
      delayed.release()
      if (expected) await markSeen(page, mark)
    }
    assert.equal(editorRequests.length, 1)
  } finally {
    delayed?.release()
  }
}

async function recovery(page, { editorRequests }, scenario) {
  const matches = url => url.pathname === editor
  let stalled
  if (scenario === 'failed') await page.route(matches, async route => {
    if (!new URL(route.request().url()).search) await route.abort('failed')
    else await route.continue()
  })
  else stalled = await hold(page, matches, { first: true })
  try {
    await open(page)
    await markSeen(page, mark)
    assert.equal(editorRequests.length, 0)
    const button = await readyForInput(page)
    await button.press('Enter')
    if (stalled) {
      await stalled.requested
      const live = page.locator(loading)
      await expect(live).toHaveText('正在加载评论编辑器…')
      await expect(page.locator(editHost)).toHaveAttribute('aria-busy', 'true')
      await expect(button).toBeFocused()
      const animations = await live.evaluate(element => [getComputedStyle(element).animationName, getComputedStyle(element, '::before').animationName])
      assert.equal(animations.every(animation => animation === 'none'), scenario === 'reduced')
      await button.press('Enter')
      await page.locator('h1').scrollIntoViewIfNeeded()
      await expect(page.locator('h1')).toBeInViewport()
      assert.equal(editorRequests.length, 1)
      if (scenario === 'reduced') {
        stalled.release()
        await editable(page)
        return
      }
    }
    const error = page.locator('[data-comment-editor-error]')
    const retry = page.locator('[data-comment-editor-retry]')
    await expect(error).toHaveText(scenario === 'timeout' ? '评论编辑器加载超时。' : '无法加载评论编辑器。', { timeout: 17_000 })
    await expect(retry).toBeFocused()
    await expect(page.locator(loading)).toBeEmpty()
    await expect(page.locator(editHost)).not.toHaveAttribute('aria-busy', 'true')
    if (stalled) {
      stalled.release()
      await page.waitForFunction(editor => performance.getEntriesByType('resource').some(entry => new URL(entry.name).pathname === editor), editor)
      await expect(retry).toBeFocused()
      await expect(page.locator(editHost + '[data-v-app]')).toHaveCount(0)
    }
    await retry.press('Enter')
    await editable(page)
    assert.equal(editorRequests.length, 2)
  } finally {
    stalled?.release()
  }
}

try {
  for (const profile of profiles) {
    for (const layout of mobileOnly ? layouts.slice(1) : layouts) {
      await fresh(layout, profile, 'read', readOnly)
      if (job.pair === 'calibration') continue
      if (!job.cover && !job.readOnly) {
        await fresh(layout, profile, 'early', (page, state) => activation(page, state, true))
        await fresh(layout, profile, 'after', (page, state) => activation(page, state, false))
      }
    }
  }
  if (job.optimized && job.pair !== 'calibration' && job.trial === 0) {
    await fresh(layouts[1], slow, 'permalink', (page, state) => readOnly(page, state, target))
    if (!job.cover && !job.readOnly) {
      for (const scenario of ['failed', 'timeout', 'reduced']) {
        await fresh(layouts[1], slow, scenario, (page, state) => recovery(page, state, scenario),
          { saved: true, reduced: scenario === 'reduced' })
      }
      await fresh(layouts[1], slow, 'visibility', async (page, { editorRequests }) => {
        await open(page)
        await page.waitForTimeout(350)
        assert.equal(editorRequests.length, 0)
        await page.evaluate(() => {
          window.fixtureVisibility = 'visible'
          document.dispatchEvent(new Event('visibilitychange'))
        })
        await markSeen(page, readyAssets)
        assert.equal(editorRequests.length, 1)
      }, { hidden: true })
      await fresh(layouts[1], slow, 'during', async (page, { editorRequests }) => {
        const loadingAsset = await hold(page, url => url.pathname === editor)
        try {
          await open(page)
          await loadingAsset.requested
          const button = await readyForInput(page)
          await button.tap()
          await expect(page.locator(loading)).toHaveText('正在加载评论编辑器…')
          assert.equal(editorRequests.length, 1)
          loadingAsset.release()
          await editable(page)
          assert.equal(editorRequests.length, 1)
        } finally { loadingAsset.release() }
      })
      await fresh(layouts[1], slow, 'blocked', async (page, { editorRequests }) => {
        const related = await holdLegacyNeighbors(page)
        try {
          await open(page)
          const menu = page.locator('button[aria-controls="public-header-menu"]')
          await menu.tap()
          await expect(menu).toHaveAttribute('aria-expanded', 'true')
          const response = page.waitForResponse(response => response.url().includes('/related.aeds?'))
          related.release()
          await response
          await page.waitForTimeout(350)
          assert.equal(editorRequests.length, 0)
          await menu.tap()
          await markSeen(page, readyAssets)
          assert.equal(editorRequests.length, 1)
        } finally { related.release() }
      })
      await fresh(layouts[1], slow, 'offscreen', async (page, state) => {
        await page.addInitScript(() => {
          document.addEventListener('DOMContentLoaded', () => {
            const offscreen = document.createElement('img')
            offscreen.loading = 'lazy'
            offscreen.src = '/fixture-lazy-image.png'
            offscreen.style.cssText = 'display:block; margin-top:4000px; width:40px; height:40px'
            document.querySelector('[data-fsus-article-read-body]').append(offscreen)
          }, { once: true })
        })
        await readOnly(page, state)
        assert.equal(await page.locator('img[src="/fixture-lazy-image.png"]').evaluate(image => image.complete), false)
      })
    }
    if (job.cover) await fresh(layouts[1], slow, 'cover-error', async (page, state) => {
      await page.route(url => url.pathname === job.cover, route => route.abort('failed'))
      await readOnly(page, state)
      assert.equal(await page.locator('.article-cover').evaluate(image => image.complete && image.naturalWidth === 0), true)
    })
  }
  if (job.proof && !job.cover) {
    await fresh(layouts[0], 'loopback', 'proof', async (page, state) => {
      const proof = page.waitForResponse(response => response.url().endsWith('/read/submit.aeds'), { timeout: 20_000 })
      await readOnly(page, state)
      assert.equal((await proof).status(), 200)
    })
  }
  const tag = [job.cover ? 'cover' : 'plain', 'idle', job.pair, job.trial, job.limb, job.label].join('-')
  await writeFile(join(job.output, tag + '.json'), JSON.stringify({ ...job, cookies: undefined, rows }, null, 2) + '\n')
  console.log(tag, rows.map(({ scenario, layout, profile, readingReady, click, editable, editorStart }) =>
    [scenario, layout, profile, [readingReady, editorStart, click, editable].map(value => value == null ? value : Math.round(value))]))
} finally {
  await browser.close()
}
