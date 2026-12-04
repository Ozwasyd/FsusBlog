import assert from 'node:assert/strict'
import { mkdir, readFile, writeFile } from 'node:fs/promises'
import { createRequire } from 'node:module'
import { join } from 'node:path'

const requireFromWeb = createRequire(new URL('../../web/src/Web/package.json', import.meta.url))
const { chromium, expect } = requireFromWeb('@playwright/test')
const job = JSON.parse(process.env.FSUS_ARTICLE_PILOT_JOB)
const browser = await chromium.launch({
  executablePath: process.env.FSUS_BROWSER_EXECUTABLE || undefined,
  args: ['--no-sandbox', '--disable-dev-shm-usage'],
})
const pilot = job.variant === 'pilot'
const url = `${job.origin}/article/${job.article}`
const rootComment = '#comment-321'
const pageTwo = '#comment-300'
const commentLink = '#comment-400'
const manifest = pilot && JSON.parse(await readFile(join(job.dist, 'sfc/public-article/manifest.json'), 'utf8'))
const editorRequest = request => pilot && new URL(request.url()).pathname === '/' + manifest.deferred.script
const quadrants = [
  ['desktop-light', { width: 1280, height: 800 }, 'light', false],
  ['desktop-dark', { width: 1280, height: 800 }, 'dark', false],
  ['mobile-light', { width: 390, height: 844 }, 'light', true],
  ['mobile-dark', { width: 390, height: 844 }, 'dark', true],
]
const rows = []

async function context(viewport, colorScheme, mobile, signedIn = false) {
  const ctx = await browser.newContext({ viewport, colorScheme, isMobile: mobile, hasTouch: mobile, locale: 'zh-CN' })
  if (signedIn) await ctx.addCookies(job.cookies.map(([name, value]) => ({ name, value, url: job.origin, httpOnly: true })))
  await ctx.addInitScript(() => {
    // This suite checks the explicit-only path, including retry and zero speculative requests.
    Object.defineProperty(navigator, 'connection', { value: { saveData: true } })
    window.articleLcp = 0
    new PerformanceObserver(list => {
      for (const entry of list.getEntries()) window.articleLcp = entry.startTime
    }).observe({ type: 'largest-contentful-paint', buffered: true })
  })
  return ctx
}

function observe(page) {
  const urls = []
  const errors = []
  page.on('request', request => urls.push(request.url()))
  page.on('pageerror', error => errors.push(error.message))
  return { urls, errors }
}

async function initial(page, path = '', content = rootComment) {
  const response = await page.goto(url + path)
  assert.equal(response.status(), 200)
  const html = await response.text()
  if (pilot) {
    assert.ok(html.includes('/' + manifest.enhancement), 'expected admitted SFC reading entry')
    assert.ok(!html.includes('modulepreload'), 'article HTML includes unconditional modulepreload')
    assert.ok(!html.includes('vue-vendor'), 'article HTML references Vue vendor')
  }
  await expect(page.locator('h1')).toHaveText(job.title)
  await expect(page.locator(content)).toBeVisible()
  await expect(page.locator('.public-initial-brand')).toHaveAccessibleName(/\S/)
}

function noVue(urls) {
  if (!pilot) return
  const js = urls.map(name => new URL(name).pathname).filter(path => /\.(?:m?js)$/.test(path))
  assert.deepEqual([...new Set(js)], ['/' + manifest.enhancement])
}

async function metrics(page) {
  await page.evaluate(() => document.fonts.ready)
  // Give LCP and post-render requests a fixed observation window before input.
  await page.waitForTimeout(1200)
  return page.evaluate(() => {
    const resources = performance.getEntriesByType('resource').filter(entry =>
      /\.(?:m?js)$/.test(new URL(entry.name).pathname))
    const h1 = document.querySelector('h1')
    const bounds = h1.getBoundingClientRect().toJSON()
    const style = getComputedStyle(h1)
    return {
      jsNetworkBytes: resources.reduce((total, entry) => total + entry.transferSize, 0),
      jsBodyBytes: resources.reduce((total, entry) => total + (entry.transferSize ? entry.encodedBodySize : 0), 0),
      lcpMs: Math.round(window.articleLcp),
      geometry: { x: bounds.x, y: bounds.y, width: bounds.width, height: bounds.height,
        font: style.fontFamily, fontSize: style.fontSize, text: style.color },
    }
  })
}

async function editorInteraction(page, retry = false) {
  const editor = page.locator('.public-comment-composer textarea')
  const trigger = pilot ? page.locator('[data-comment-write]') : editor
  await expect(trigger).toBeVisible()
  if (retry) {
    // Abort the first module request and let the user recover via the visible retry action.
    await trigger.evaluate(element => element.addEventListener('click', () => {
      window.articleEditorActivated = true
    }, { once: true, capture: true }))
    await page.route(requestUrl => new URL(requestUrl).pathname === '/' + manifest.deferred.script,
      async route => {
        await page.waitForFunction(() => window.articleEditorActivated)
        await route.abort()
      }, { times: 1 })
    await trigger.press('Enter')
    await expect(page.locator('[data-comment-editor-error]')).toBeVisible()
    await expect(page.locator('[data-comment-editor-retry]')).toBeFocused()
  }
  const button = retry ? page.locator('[data-comment-editor-retry]') : trigger
  await button.evaluate(element => element.addEventListener('click', () => {
    window.articleClick = performance.now()
    const ready = () => {
      const field = document.querySelector('.public-comment-composer textarea')
      if (!field || field.disabled || field.readOnly || field !== document.activeElement) return
      window.articleReady = performance.now()
      observer.disconnect()
      document.removeEventListener('focusin', ready)
    }
    const observer = new MutationObserver(ready)
    observer.observe(document.body, { subtree: true, childList: true, attributes: true,
      attributeFilter: ['disabled', 'readonly'] })
    document.addEventListener('focusin', ready)
    ready()
  }, { once: true, capture: true }))
  if (retry) await button.press('Enter')
  else await button.click()
  await expect(editor).toBeEditable({ timeout: 15_000 })
  await expect(editor).toBeFocused()
  const elapsed = await page.evaluate(() => Math.round(window.articleReady - window.articleClick))
  assert.ok(Number.isFinite(elapsed) && elapsed >= 0, 'missing click-to-editable observation')
  await expect(editor).toHaveAccessibleName(/\S/)
  await editor.fill('Pilot editable field check')
  await expect(editor).toHaveValue('Pilot editable field check')
  return elapsed
}

async function measure(layout, viewport, colorScheme, mobile) {
  const reader = await context(viewport, colorScheme, mobile)
  const page = await reader.newPage()
  const trace = observe(page)
  for (const cache of ['cold', 'warm']) {
    trace.urls.length = 0
    await initial(page)
    const numbers = await metrics(page)
    assert.ok(numbers.lcpMs > 0, 'LCP entry was never observed')
    noVue(trace.urls)
    assert.deepEqual(trace.errors, [])
    rows.push({ layout, cache, scenario: 'read', ...numbers })
    if (cache === 'cold') {
      await page.screenshot({ path: join(job.output, `${job.variant}-${layout}.png`) })
    }
    await page.goto('about:blank')
  }
  await reader.close()

  const signed = await context(viewport, colorScheme, mobile, true)
  const editor = await signed.newPage()
  const editorTrace = observe(editor)
  for (const cache of ['cold', 'warm']) {
    editorTrace.urls.length = 0
    await initial(editor)
    noVue(editorTrace.urls)
    const clickToEditableMs = await editorInteraction(editor)
    if (pilot) {
      assert.equal(editorTrace.urls.filter(url => new URL(url).pathname === '/' + manifest.deferred.script).length, 1)
      assert.equal(await editor.locator('[data-fsus-article-pilot][data-v-app], main[data-v-app], article[data-v-app]').count(), 0)
    }
    assert.deepEqual(editorTrace.errors, [])
    rows.push({ layout, cache, scenario: 'edit', clickToEditableMs })
    await editor.goto('about:blank')
  }
  await signed.close()
}

async function verify() {
  const [, viewport, colorScheme, mobile] = quadrants[0]
  const read = await context(viewport, colorScheme, mobile)
  const page = await read.newPage()
  const trace = observe(page)
  const proof = page.waitForResponse(response => response.url().endsWith('/read/submit.aeds'), { timeout: 18_000 })
  await initial(page)
  assert.equal((await proof).status(), 200)
  noVue(trace.urls)
  const theme = page.getByRole('button', { name: '主题' })
  await theme.press('ArrowDown')
  await expect(page.getByRole('menuitemradio').first()).toBeFocused()
  await page.keyboard.press('Escape')
  await expect(theme).toBeFocused()
  await page.getByRole('button', { name: '加载更多评论' }).click()
  await expect(page.locator(pageTwo)).toBeVisible()
  noVue(trace.urls)
  if (pilot) {
    await page.goto('about:blank')
    trace.urls.length = 0
    await initial(page, commentLink, commentLink)
    await expect(page.locator(commentLink)).toBeFocused()
    await expect(page.locator(commentLink).getByRole('link', { name: /\S/ })).toBeVisible()
    noVue(trace.urls)
    await page.screenshot({ path: join(job.output, 'pilot-comment-permalink.png') })
  }
  assert.deepEqual(trace.errors, [])
  await read.close()

  if (!pilot) return
  const signed = await context(viewport, colorScheme, mobile, true)
  const write = await signed.newPage()
  const writes = observe(write)
  await initial(write)
  noVue(writes.urls)
  await editorInteraction(write, true)
  const confirm = write.locator('.public-comment-composer').getByRole('checkbox')
  await expect(confirm).toHaveAccessibleName(/\S/)
  await confirm.press('Space')
  await expect(confirm).toBeChecked()
  const submit = write.waitForResponse(response => response.url().endsWith('/comments/submit.aeds'))
  await write.locator('.public-comment-composer button[type=submit]').click()
  assert.equal((await submit).status(), 200)
  await expect(write.locator('[data-comment-status]')).toHaveText('评论已公开发布。')
  await expect(write.locator('[data-comment-list]').getByText('Pilot editable field check', { exact: true })).toBeVisible()
  assert.equal(writes.urls.filter(url => new URL(url).pathname === '/' + manifest.deferred.script).length, 2)
  assert.deepEqual(writes.errors, [])
  await signed.close()
}

try {
  await mkdir(job.output, { recursive: true })
  if (job.measure) {
    for (const [layout, viewport, scheme, mobile] of quadrants) await measure(layout, viewport, scheme, mobile)
    await writeFile(join(job.output, `${job.variant}-${job.trial}.json`),
      JSON.stringify({ variant: job.variant, trial: job.trial, revision: job.revision, browser: browser.version(), rows }, null, 2) + '\n')
  } else {
    await verify()
    console.log(`${job.variant}: visible read proof, roots and pagination${pilot ? ', permalink, lazy retry, focus and submission' : ''} passed`)
  }
} finally {
  await browser.close()
}
