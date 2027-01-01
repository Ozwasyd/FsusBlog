// Only the isolated fixture may supply the port and article ID.
import { createRequire } from 'node:module'
import { resolve } from 'node:path'
import { createInterface } from 'node:readline'

const { chromium } = createRequire(resolve('package.json'))('@playwright/test')
const [port, article, timeout] = process.argv.slice(2).map(Number)
const origin = `http://127.0.0.1:${port}`
const browser = await chromium.launch({ executablePath: process.env.FSUS_BROWSER_EXECUTABLE || undefined })
try {
  console.log(JSON.stringify({ version: browser.version() }))
  for await (const _ of createInterface({ input: process.stdin })) {
    const context = await browser.newContext({ viewport: { width: 1280, height: 800 }, serviceWorkers: 'block' })
    let result
    try {
      await context.route('**/*', route => new URL(route.request().url()).origin === origin
        ? route.continue() : route.abort())
      const page = await context.newPage()
      const response = await page.goto(`${origin}/article/${article}`, { waitUntil: 'load', timeout })
      if (!response) throw new Error('No navigation response')
      if (response.ok()) await page.locator('h1').filter({ hasText: 'FsusBlogV3' }).first().waitFor({ timeout })
      result = { status: response.status(), bytes: (await response.body()).length }
    } catch (error) {
      result = error.name === 'TimeoutError' ? { timeout: true } : { invalid: true }
    } finally {
      await context.close()
    }
    console.log(JSON.stringify(result))
  }
} finally {
  await browser.close()
}
