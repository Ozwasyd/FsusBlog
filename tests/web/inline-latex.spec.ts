import { expect, test } from '@playwright/test'

const MATH_ARTICLE_ID = process.env.FSUSBLOG_E2E_MATH_ARTICLE_ID || ''
const MATH_TABLE_ARTICLE_ID = process.env.FSUSBLOG_E2E_MATH_TABLE_ARTICLE_ID || ''

test.describe('inline and nested LaTeX rendering', () => {
  test('renders inline $...$, \\(...\\), and nested heading/emphasis/link LaTeX without triggering on currency', async ({ page }) => {
    test.skip(!MATH_ARTICLE_ID, 'Requires run_web_e2e.py math article fixture')

    const crashes: Error[] = []
    page.on('pageerror', error => crashes.push(error))

    const response = await page.goto(`/article/${MATH_ARTICLE_ID}`, { waitUntil: 'networkidle' })
    expect(response?.status()).toBe(200)
    const ssrHtml = await response!.text()
    // Inline-only math must cause server analyze_markdown() to exit the lightweight SFC pilot
    // so FsusMarkdownRenderer takes over cleanly.
    expect(ssrHtml).not.toContain('data-fsus-article-pilot')
    expect(ssrHtml).toContain('fsus-math-inline')

    const renderer = page.locator('[data-fsus-article-read-body] [data-markdown-renderer]')
    await expect(renderer).toBeVisible()
    await expect(renderer).toHaveAttribute('aria-busy', 'false')

    // All 10 inline/nested formulas must finish rendering (9 native MathML + 1 KaTeX matrix)
    // with zero unresolved placeholders and zero KaTeX parse errors.
    await expect(renderer.locator('[data-latex-placeholder="true"]')).toHaveCount(0)
    await expect(renderer.locator('[data-latex-rendered]')).toHaveCount(10)
    await expect(renderer.locator('[data-latex-rendered] math')).toHaveCount(10)
    await expect(renderer.locator('[data-latex-rendered="katex"]')).toHaveCount(1)
    await expect(renderer.locator('.katex-error')).toHaveCount(0)

    // Verify nested containers preserve structure around rendered formulas.
    await expect(renderer.locator('h2 [data-latex-rendered] math')).toHaveCount(1)
    await expect(renderer.locator('strong [data-latex-rendered] math')).toHaveCount(2)
    await expect(renderer.locator('em [data-latex-rendered] math')).toHaveCount(3)
    await expect(renderer.locator('a[href="/archive"] [data-latex-rendered] math')).toHaveCount(2)

    // Verify literal currency prices stay plain text with no spurious math elements.
    const currencyParagraph = renderer.locator('p', { hasText: 'Literal currency prices' })
    await expect(currencyParagraph).toHaveText('Literal currency prices $5 and $10 stay plain text.')
    await expect(currencyParagraph.locator('[data-latex-rendered], math')).toHaveCount(0)

    // Verify no horizontal overflow on the article surface across desktop & mobile viewports.
    const overflow = await page.evaluate(() => document.documentElement.scrollWidth - document.documentElement.clientWidth)
    expect(overflow).toBeLessThanOrEqual(1)
    expect(crashes).toEqual([])
  })

  test('renders inline and nested LaTeX inside GFM table cells including pipes in math', async ({ page }) => {
    test.skip(!MATH_TABLE_ARTICLE_ID, 'Requires run_web_e2e.py table math article fixture')

    const crashes: Error[] = []
    page.on('pageerror', error => crashes.push(error))

    const response = await page.goto(`/article/${MATH_TABLE_ARTICLE_ID}`, { waitUntil: 'networkidle' })
    expect(response?.status()).toBe(200)

    const renderer = page.locator('[data-fsus-article-read-body] [data-markdown-renderer]')
    await expect(renderer).toBeVisible()
    await expect(renderer).toHaveAttribute('aria-busy', 'false')

    await expect(renderer.locator('[data-latex-placeholder="true"]')).toHaveCount(0)
    await expect(renderer.locator('table td [data-latex-rendered] math')).toHaveCount(4)
    await expect(renderer.locator('table td strong [data-latex-rendered] math')).toHaveCount(1)
    await expect(renderer.locator('.katex-error')).toHaveCount(0)
    expect(crashes).toEqual([])
  })
})
