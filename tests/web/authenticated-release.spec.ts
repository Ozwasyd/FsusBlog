import { expect, test, type Page } from '@playwright/test'

async function virtualPasskey(page: Page, baseURL: string) {
  const context = page.context()
  await context.addCookies([{ name: 'fsus_locale', value: 'en', url: baseURL }])
  const authenticator = await context.newCDPSession(page)
  await authenticator.send('WebAuthn.enable')
  await authenticator.send('WebAuthn.addVirtualAuthenticator', {
    options: {
      protocol: 'ctap2',
      transport: 'internal',
      hasResidentKey: true,
      hasUserVerification: true,
      isUserVerified: true,
      automaticPresenceSimulation: true,
    },
  })
  return authenticator
}

test('authenticates with a Passkey and uses authoring, Canvas, inbox, Ops and Shield', async ({ page, baseURL }, info) => {
  const tickets = JSON.parse(process.env.FSUSBLOG_E2E_ADMIN_TICKETS ?? '{}') as Record<string, string[]>
  const ticket = tickets[info.project.name]?.[info.retry]
  if (!ticket || !baseURL) throw new Error('Use run_web_e2e.py to provision the isolated browser principal')

  const authenticator = await virtualPasskey(page, baseURL)
  const crashes: Error[] = []
  page.on('pageerror', error => crashes.push(error))

  await page.goto('/login?redirect=%2Fadmin%2Fops')
  await page.getByRole('button', { name: 'Set up your first Passkey' }).click()
  await page.getByLabel('One-time setup ticket').fill(ticket)
  await page.getByRole('button', { name: 'Create Passkey', exact: true }).click()
  await expect(page.getByText('Passkey created. Log in with your Passkey.')).toBeVisible()
  await page.getByRole('button', { name: 'Log in with Passkey' }).click()
  await expect(page).toHaveURL(/\/admin\/ops$/)
  await expect(page.getByText('Writable Release Active')).toBeVisible()

  const cluster = page.waitForResponse(response => new URL(response.url()).pathname === '/api/binary/author/ops/cluster/status')
  await page.getByRole('button', { name: 'Refresh', exact: true }).click()
  expect((await cluster).status()).toBe(200)

  await page.goto('/admin/shield')
  await expect(page.getByText('Live WAF & Risk Overview')).toBeVisible()
  await expect(page.getByText('Active Rules', { exact: true })).toBeVisible()
  const shield = page.waitForResponse(response => new URL(response.url()).pathname === '/api/binary/admin/security/overview')
  await page.getByRole('button', { name: 'Refresh', exact: true }).click()
  expect((await shield).status()).toBe(200)

  const title = `Browser release draft ${info.project.name} ${info.retry}`
  await page.goto('/admin/articles/write')
  await page.locator('#article-title').fill(title)
  await page.locator('#article-body').fill('A saved draft from the release browser suite.')
  const saved = page.waitForResponse(response => new URL(response.url()).pathname === '/api/v2/authoring/save.aeds')
  await page.getByRole('button', { name: 'Save draft', exact: true }).click()
  expect((await saved).status()).toBe(200)
  await expect(page).toHaveURL(/\/admin\/articles\/edit\/\d+$/)
  await page.reload()
  await expect(page.locator('#article-title')).toHaveValue(title)

  const canvasTitle = `Browser Canvas ${info.project.name} ${info.retry}`
  await page.goto('/admin/canvas')
  await page.getByRole('button', { name: 'New Canvas', exact: true }).click()
  await page.getByLabel('Canvas title').fill(canvasTitle)
  const canvas = page.waitForResponse(response => new URL(response.url()).pathname === '/api/v2/authoring/canvas/documents/write.aeds')
  await page.getByRole('button', { name: 'Save Canvas', exact: true }).click()
  expect((await canvas).status()).toBe(200)
  await expect(page.getByRole('heading', { name: canvasTitle, exact: true })).toBeVisible()

  await page.goto('/admin/interaction')
  await authenticator.send('Network.enable')
  const inboxStatuses: number[] = []
  const inboxRequests = new Set<string>()
  authenticator.on('Network.webSocketCreated', event => {
    if (new URL(event.url).pathname === '/api/v2/admin/identity/inbox/wake') inboxRequests.add(event.requestId)
  })
  authenticator.on('Network.webSocketHandshakeResponseReceived', event => {
    if (inboxRequests.has(event.requestId)) inboxStatuses.push(event.response.status)
  })
  await page.getByRole('tab', { name: 'Support inbox' }).click()
  await expect.poll(() => inboxStatuses).toContain(101)
  expect(crashes).toEqual([])
})

test('submits a PQ anonymous comment without forwarding the signed-in reader credentials', async ({ page, baseURL }, info) => {
  const articleId = process.env.FSUSBLOG_E2E_ARTICLE_ID
  if (!articleId || !baseURL) throw new Error('Use run_web_e2e.py to provision the isolated article')
  await virtualPasskey(page, baseURL)
  const crashes: Error[] = []
  page.on('pageerror', error => crashes.push(error))

  await page.goto('/register')
  await page.getByText('I have read and agree to the guidelines.', { exact: true }).click()
  await page.getByRole('button', { name: 'Create Passkey', exact: true }).click()
  await expect(page.getByText(/Your reader account and Passkey have been created/)).toBeVisible()
  await page.goto(`/login?redirect=%2Farticle%2F${articleId}`)
  await page.getByRole('button', { name: 'Log in with Passkey' }).click()
  await expect(page).toHaveURL(new RegExp(`/article/${articleId}$`))
  await page.getByText('Anonymous', { exact: true }).click()
  const body = page.getByPlaceholder('Write an anonymous comment (sent without session cookies)…')
  await body.fill(`Anonymous browser acceptance ${info.project.name} ${info.retry}.`)
  const submission = page.waitForResponse(response => new URL(response.url()).pathname === '/api/binary/comment/anonymous')
  await page.getByRole('button', { name: 'Post anonymously', exact: true }).click()
  const response = await submission
  expect(response.status()).toBe(200)
  const headers = await response.request().allHeaders()
  expect(headers.cookie).toBeUndefined()
  expect(headers.authorization).toBeUndefined()
  await expect(body).toHaveValue('')
  expect(crashes).toEqual([])
})
