import { createSessionExpiry, createSessionRead } from './sessionLifecycle'
import { computed, shallowRef } from 'vue'
import { api, ApiError, type Session } from '../../Contracts/client'
import type { Factor } from '../../Contracts/mfa'
import { hasSiteRefreshCookie, signOutSiteRefresh } from '../../Contracts/site-refresh'
import { announceSiteAuthChange, readSiteAuthority, refreshSiteAuthority, withSiteAuthMutation } from './site-refresh-coordination'

const authority = shallowRef<{ session: Session | null; identity: number; credential: number }>({
  session: null, identity: 0, credential: 0,
})
let requestEpoch = 0
let mutation: number | undefined
let pendingMfa: string | undefined

export const currentSession = computed(() => authority.value.session)
export const currentAuthorSession = computed(() => authority.value.session?.canAuthor ? authority.value.session : null)
export const identityEpoch = computed(() => authority.value.identity)
export const credentialEpoch = computed(() => authority.value.credential)

function updateSession(value: Session | null, newLogin = false) {
  const observed = authority.value
  const previous = observed.session
  const next = value && value.expiresAt > Date.now() ? value : null
  const changed = newLogin || previous?.generation !== next?.generation || previous?.name !== next?.name ||
    previous?.canAuthor !== next?.canAuthor || previous?.siteRefresh !== next?.siteRefresh ||
    previous?.appearanceEnabled !== next?.appearanceEnabled || previous?.siteConfigEnabled !== next?.siteConfigEnabled ||
    (previous?.siteSessionContinuity ?? previous?.siteSessionId) !== (next?.siteSessionContinuity ?? next?.siteSessionId)
  const replacedCredential = previous?.siteSessionId !== next?.siteSessionId ||
    previous?.permissionSession !== next?.permissionSession
  if (!changed && !replacedCredential && previous?.expiresAt === next?.expiresAt && (previous === null) === (next === null)) {
    return
  }
  authority.value = {
    session: next,
    identity: observed.identity + Number(changed),
    credential: observed.credential + Number(changed || replacedCredential),
  }
  scheduleExpiry(next)
}

export function invalidateSession() {
  const session = authority.value.session
  if (session?.siteRefresh === 'persistent' && session.siteSessionId && session.expiresAt > Date.now()) {
    void recheckCredential(session.siteSessionId, AbortSignal.timeout(5000))
  } else {
    requestEpoch++
    updateSession(null)
  }
}

const scheduleExpiry = createSessionExpiry(() => authority.value.session, invalidateSession)
export const refreshSession = createSessionRead({
  blocked: () => mutation !== undefined || pendingMfa !== undefined,
  begin: () => ++requestEpoch,
  current: request => request === requestEpoch,
  session: () => authority.value.session,
  update: updateSession,
  read: (signal, rotate, admissible) => rotate ? refreshSiteAuthority(admissible, signal) : readSiteAuthority(signal),
})

export async function recheckCredential(handle: string, signal: AbortSignal): Promise<void> {
  if (signal.aborted || handle !== authority.value.session?.siteSessionId) return
  await refreshSession(signal, false).catch(() => {})
}

export async function signIn(ticket: string, signal?: AbortSignal) {
  pendingMfa = undefined
  await mutateLogin(() => api.signIn(ticket, signal), signal)
}

export type PasskeySignInResult =
  | { kind: 'reader' }
  | { kind: 'admin' }
  | { kind: 'mfa'; token: string }
  | { kind: 'aborted' }

export async function signInWithPasskey(signal?: AbortSignal, rememberMe = false): Promise<PasskeySignInResult> {
  pendingMfa = undefined
  const box: { outcome: PasskeySignInResult } = { outcome: { kind: 'aborted' } }
  const accepted = await mutateLogin(async () => {
    const { loginWithPasskey } = await import('../../Contracts/passkey')
    const result = await loginWithPasskey(signal, rememberMe)
    if (result.status === 'mfa') {
      box.outcome = { kind: 'mfa', token: result.token }
      return null
    }
    box.outcome = { kind: result.role }
    return result.session
  }, signal)
  if (!accepted) return { kind: 'aborted' }
  const { outcome } = box
  if (outcome.kind === 'mfa') pendingMfa = outcome.token
  return outcome
}

export async function signInWithMfa(token: string, factor: Factor, signal?: AbortSignal) {
  if (await mutateLogin(async () => {
    const { completeMfaLogin } = await import('../../Contracts/mfa')
    return completeMfaLogin(token, factor, signal)
  }, signal)) cancelMfaLogin(token)
}

export function cancelMfaLogin(token: string) {
  if (pendingMfa === token) pendingMfa = undefined
}

export async function registerFirstPasskey(ticket: string, signal?: AbortSignal) {
  pendingMfa = undefined
  await mutateLogin(async () => {
    const { beginPasskeyProvision, completePasskeyProvision } = await import('../../Contracts/passkey')
    const started = await beginPasskeyProvision(ticket, signal)
    await completePasskeyProvision(started, signal)
    return null
  }, signal)
}

async function mutateLogin(perform: () => Promise<Session | null | undefined>, signal?: AbortSignal) {
  const request = ++requestEpoch
  mutation = request
  try {
    return await withSiteAuthMutation(signal, async () => {
      if (request !== requestEpoch || signal?.aborted) return false
      const value = await perform()
      if (request !== requestEpoch || signal?.aborted) return false
      if (value !== undefined) {
        updateSession(value, true)
        if (value) announceSiteAuthChange()
      }
      return true
    })
  } finally {
    if (mutation === request) mutation = undefined
  }
}

export async function signOut(signal?: AbortSignal) {
  pendingMfa = undefined
  const epoch = authority.value.identity
  const author = authority.value.session?.canAuthor === true
  const persistent = authority.value.session?.siteRefresh === 'persistent'
  const request = ++requestEpoch
  mutation = request
  try {
    await withSiteAuthMutation(signal, async () => {
      if (request !== requestEpoch || signal?.aborted) return
      let draftScope: typeof import('./authoring/draftScope') | undefined
      if (author) {
        try {
          draftScope = await import('./authoring/draftScope')
          await draftScope.verifyDraftScope(epoch, () => request === requestEpoch && epoch === identityEpoch.value,
            () => currentAuthorSession.value?.siteSessionId, signal)
        } catch (error) {
          if (!(error instanceof ApiError && error.status === 401)) {
            // Best-effort draft scope capture before sign-out completes.
          }
        }
      }
      if (request !== requestEpoch || signal?.aborted) return
      updateSession(null)
      if (author) await (draftScope ?? await import('./authoring/draftScope')).purgeVerifiedDraftScope(epoch).catch(() => {})
      const hasRefresh = persistent || await hasSiteRefreshCookie(signal)
      if (request !== requestEpoch || signal?.aborted) return
      if (hasRefresh) await signOutSiteRefresh(signal)
      else await api.signOut(signal)
      announceSiteAuthChange()
    })
  } finally {
    if (mutation === request) mutation = undefined
  }
}
