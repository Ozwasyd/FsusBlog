import { setTimeout as delay } from 'node:timers/promises'
import { WireRoutes } from '../../src/Contracts/wire.generated.ts'
import { exactButton, exactLabel, exactText, roleWithExactName } from './role-locators.mjs'
import { assertStatus } from './response-status-fixture.mjs'
import { waitForPathResponse } from './response-wait-fixture.mjs'

async function clickWithRateLimitRetry(page, beginPath, completePath, buttonLabel, prepare) {
  for (let attempt = 0; attempt < 2; attempt++) {
    await prepare?.()
    const begin = waitForPathResponse(page, () => beginPath, 'POST')
    const complete = waitForPathResponse(page, () => completePath, 'POST')
    complete.catch(() => {})
    await exactButton(page, buttonLabel).click()
    const beginResp = await begin
    if (beginResp.status() === 429 && attempt === 0) {
      await delay(61_000)
      continue
    }
    assertStatus(beginResp, 200)
    const completeResp = await complete
    if (completeResp.status() === 429 && attempt === 0) {
      await delay(61_000)
      continue
    }
    return completeResp
  }
  throw new Error(`Passkey ceremony ${completePath} did not complete after rate-limit window reset.`)
}

export function addAuthenticator(cdp) {
  return cdp.send('WebAuthn.addVirtualAuthenticator', { options: {
    protocol: 'ctap2', transport: 'internal', hasResidentKey: true, hasUserVerification: true,
    isUserVerified: true, automaticPresenceSimulation: true,
  } })
}

export async function enableAuthenticator(context, page) {
  const cdp = await context.newCDPSession(page)
  await cdp.send('WebAuthn.enable')
  const { authenticatorId } = await addAuthenticator(cdp)
  return { cdp, authenticatorId }
}

export async function signInFreshAdmin(page, origin, bootstrap, onAccess) {
  await enableAuthenticator(page.context(), page)
  await page.context().addCookies([{ name: 'fsus_locale', value: 'en', url: origin }])
  await page.goto(origin + '/admin/identity')
  await page.waitForURL(url => url.origin === origin && url.pathname === '/login')
  await onAccess?.(page)
  await exactButton(page, 'Set up your first Passkey').click()
  const registration = await clickWithRateLimitRetry(page, WireRoutes.PasskeyProvisionBegin, WireRoutes.PasskeyProvisionComplete,
    'Create Passkey', () => exactLabel(page, 'One-time setup ticket').fill(bootstrap))
  assertStatus(registration, 200)
  await exactText(page, 'Passkey created. Log in with your Passkey.').waitFor()
  const signIn = await clickWithRateLimitRetry(page, WireRoutes.PasskeyLoginBegin, WireRoutes.PasskeyLoginComplete, 'Log in with Passkey')
  assertStatus(signIn, 200)
  await page.waitForURL(origin + '/admin/identity')
  await roleWithExactName(page, 'heading', 'Administrator session').waitFor()
}

export async function signInFreshSite(page, origin, ticket, redirect, {
  registrationPath = WireRoutes.PasskeyProvisionComplete,
} = {}) {
  const authenticator = await enableAuthenticator(page.context(), page)
  await page.context().addCookies([{ name: 'fsus_locale', value: 'en', url: origin }])
  assertStatus(await page.goto(origin + (redirect ? `/login?redirect=${redirect}` : '/login')), 200)
  await exactButton(page, 'Set up your first Passkey').click()
  await exactLabel(page, 'One-time setup ticket').fill(ticket)
  const registration = waitForPathResponse(page, () => registrationPath, 'POST')
  await exactButton(page, 'Create Passkey').click()
  assertStatus(await registration, 200)
  await exactText(page, 'Passkey created. Log in with your Passkey.').waitFor()
  await signInWithSitePasskey(page, origin, redirect)
  return authenticator
}

export async function signInWithSitePasskey(page, origin, target = '/user/identity/mfa') {
  const signIn = waitForPathResponse(page, () => WireRoutes.PasskeyLoginComplete, 'POST')
  await exactButton(page, 'Log in with Passkey').click()
  assertStatus(await signIn, 200)
  await page.waitForURL(origin + target)
}
