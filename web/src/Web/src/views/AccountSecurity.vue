<script setup lang="ts">
import { t } from '../siteLocale'
import { onMounted, onUnmounted, ref, watch, type InputHTMLAttributes } from 'vue'
import { RouterLink } from 'vue-router'
import { FsusAlert, FsusButton, FsusCopyableDetail, FsusEmptyState, FsusInlineActions, FsusFormItem, FsusInput, FsusTag, FsusPageHeader } from '@ozwasyd/fsusui'
import { beginMfaSetup, completeMfaSetup, disableMfa, mfaProfile, regenerateMfaRecoveryCodes, validMfaFactor, type MfaSetup } from '../../../Contracts/mfa'
import { ApiError } from '../../../Contracts/client'
import { proveMfaSetup } from '../../../Contracts/passkey'
import { currentSession, identityEpoch, refreshSession } from '../session'
import { announceSiteAuthChange, readSiteAuthority, withSiteAuthMutation } from '../site-refresh-coordination'
import SecuritySectionCard from '../components/SecuritySectionCard.vue'
import SiteDisplayName from './SiteDisplayName.vue'
import SitePasskeys from './SitePasskeys.vue'
import SitePqDeviceKeys from './SitePqDeviceKeys.vue'
import SiteRecoveryKey from './SiteRecoveryKey.vue'
import SiteSessions from './SiteSessions.vue'

const regenerateInputAttrs = {
  id: 'regenerate-mfa-code', autocorrect: 'off', autocapitalize: 'none', spellcheck: 'false', enterkeyhint: 'done',
} satisfies InputHTMLAttributes
const disableInputAttrs = {
  id: 'disable-mfa-code', autocorrect: 'off', autocapitalize: 'none', spellcheck: 'false', enterkeyhint: 'done',
  'aria-describedby': 'disable-mfa-hint',
} satisfies InputHTMLAttributes
const setupInputAttrs = {
  id: 'setup-mfa-code', inputmode: 'numeric', autocorrect: 'off', autocapitalize: 'none', spellcheck: 'false', enterkeyhint: 'done',
} satisfies InputHTMLAttributes

const lifetime = new AbortController()
const profile = ref<{ verifiedAt: Date | null } | null>(null)
const setup = ref<MfaSetup | null>(null)
const recovery = ref<string[]>([])
const regenerated = ref<string[]>([])
const regenerateOpen = ref(false)
const regenerateCode = ref('')
const code = ref('')
const busy = ref(false)
const error = ref('')
let regeneration: AbortController | undefined
let loadedAccountKey = ''

function hideRecoveryCodes() {
  recovery.value = []
  regenerated.value = []
}

function closeRegeneration() {
  regeneration?.abort()
  regeneration = undefined
  regenerateOpen.value = false
  regenerateCode.value = ''
  regenerated.value = []
}

function leavePage() {
  closeRegeneration()
  hideRecoveryCodes()
}

watch(identityEpoch, closeRegeneration, { flush: 'sync' })
onMounted(() => window.addEventListener('pagehide', leavePage))
onUnmounted(() => {
  lifetime.abort()
  window.removeEventListener('pagehide', leavePage)
  leavePage()
})

watch(() => {
  const session = currentSession.value
  return session ? `${session.name}\0${session.generation}` : ''
}, async (accountKey, previousKey) => {
  if (!accountKey || (previousKey && previousKey.split('\0')[0] !== accountKey.split('\0')[0])) {
    profile.value = null
    setup.value = null
    hideRecoveryCodes()
    code.value = ''
    error.value = ''
    loadedAccountKey = ''
  }
  if (!accountKey || accountKey === loadedAccountKey) return
  const epoch = identityEpoch.value
  try {
    const result = await mfaProfile(lifetime.signal)
    if (!lifetime.signal.aborted && identityEpoch.value === epoch) {
      profile.value = result
      loadedAccountKey = accountKey
    }
  } catch (failure) {
    if (lifetime.signal.aborted || identityEpoch.value !== epoch) return
    if (!(failure instanceof ApiError) || failure.status !== 404 && failure.status !== 401)
      error.value = t('account.message22')
  }
}, { immediate: true })

async function run(action: () => Promise<void>) {
  if (busy.value) return
  busy.value = true
  error.value = ''
  try { await action() }
  catch { if (!lifetime.signal.aborted) error.value = t('account.message23') }
  finally { if (!lifetime.signal.aborted) busy.value = false }
}

async function start() {
  await run(async () => {
    const epoch = identityEpoch.value
    const proof = await proveMfaSetup(lifetime.signal)
    const pending = await beginMfaSetup(proof, lifetime.signal)
    if (!lifetime.signal.aborted && identityEpoch.value === epoch) setup.value = pending
  })
}

async function verify() {
  if (!setup.value || !/^\d{6}$/.test(code.value.trim())) return
  await run(async () => {
    const epoch = identityEpoch.value
    const entered = code.value.trim()
    const codes = await changeSecuritySession(epoch, signal => completeMfaSetup(entered, signal))
    if (lifetime.signal.aborted || identityEpoch.value !== epoch) return
    recovery.value = codes
    code.value = ''
    setup.value = null
    profile.value = await mfaProfile(lifetime.signal)
    await refreshSession(lifetime.signal, false)
  })
}

async function disable() {
  const method = validMfaFactor(code.value)
  if (!method) return
  await run(async () => {
    const epoch = identityEpoch.value
    await changeSecuritySession(epoch, signal => disableMfa(method, signal))
    if (lifetime.signal.aborted || identityEpoch.value !== epoch) return
    code.value = ''
    hideRecoveryCodes()
    profile.value = await mfaProfile(lifetime.signal)
    await refreshSession(lifetime.signal, false)
  })
}

async function regenerate() {
  const factor = validMfaFactor(regenerateCode.value)
  const expected = currentSession.value?.siteSessionId
  if (busy.value || !factor || !expected || !profile.value?.verifiedAt) return
  const epoch = identityEpoch.value
  const request = new AbortController()
  const signal = AbortSignal.any([request.signal, lifetime.signal])
  regeneration = request
  const isLive = () => !signal.aborted && identityEpoch.value === epoch && currentSession.value?.siteSessionId === expected
  busy.value = true
  error.value = ''
  regenerateCode.value = ''
  hideRecoveryCodes()
  try {
    const codes = await withSiteAuthMutation(signal, async () => {
      const current = await readSiteAuthority(signal)
      if (!isLive() || current?.siteSessionId !== expected) throw new ApiError('The current browser session changed.', 409)
      const issued = await regenerateMfaRecoveryCodes(factor, expected, signal)
      if (!isLive() || (await readSiteAuthority(signal))?.siteSessionId !== expected)
        throw new ApiError('The current browser session changed.', 409)
      return issued
    })
    if (!isLive()) return
    regenerateOpen.value = false
    regenerated.value = codes
  } catch {
    if (isLive()) error.value = t('account.message24')
  } finally {
    if (regeneration === request) regeneration = undefined
    if (!lifetime.signal.aborted) busy.value = false
  }
}

function changeSecuritySession<T>(epoch: number, change: (signal: AbortSignal) => Promise<T>): Promise<T> {
  const expected = currentSession.value?.siteSessionId
  const signal = lifetime.signal
  return withSiteAuthMutation(signal, async () => {
    signal.throwIfAborted()
    const current = await readSiteAuthority(signal)
    if (identityEpoch.value !== epoch || !expected || current?.siteSessionId !== expected)
      throw new ApiError('The current browser session changed.', 409)
    const result = await change(signal)
    announceSiteAuthChange()
    return result
  })
}
</script>

<template>
  <main class="account-security">
    <FsusPageHeader class="account-page-header" :title="t('nav.security')" :subtitle="t('account.securitySummary')" />

    <div v-if="!currentSession" class="security-empty-surface">
      <FsusEmptyState variant="compact" :title="t('account.message113')">
        <p class="security-signed-out">
          <RouterLink class="security-login-link" to="/login">{{ t('page.login') }}</RouterLink>{{ ' ' }}{{ t('account.message3') }}
        </p>
      </FsusEmptyState>
    </div>

    <div v-else class="account-security-sections">
      <SiteDisplayName />

      <SecuritySectionCard heading-id="account-mfa-heading" :title="t('account.mfaSection')"
        :description="profile?.verifiedAt ? t('account.message5') : profile ? t('account.mfaDisabledSummary') : undefined"
        :has-body="Boolean(error || profile?.verifiedAt || setup || (!profile && !error))">
        <template #badge>
          <FsusTag v-if="profile?.verifiedAt" size="sm" tone="success">{{ t('account.mfaEnabledTag') }}</FsusTag>
          <FsusTag v-else-if="profile" size="sm" tone="info">{{ t('account.mfaDisabledTag') }}</FsusTag>
        </template>

        <template v-if="(profile?.verifiedAt && !regenerateOpen && !regenerated.length) || (profile && !profile.verifiedAt && !setup)" #actions>
          <FsusButton v-if="profile?.verifiedAt && !regenerateOpen && !regenerated.length" :disabled="busy" @click="regenerateOpen = true">{{ t('account.message9') }}</FsusButton>
          <FsusButton v-else-if="profile && !profile.verifiedAt && !setup" :loading="busy" @click="start">{{ t('account.message20') }}</FsusButton>
        </template>

        <FsusAlert v-if="error" :title="error" tone="danger" :closable="false" show-icon />

        <template v-if="profile?.verifiedAt">
          <div v-if="recovery.length || regenerated.length" class="security-subpanel" aria-live="polite">
            <h3 class="security-subpanel-title">{{ t('account.message6') }}</h3>
            <FsusAlert tone="warning">{{ t('account.message7') }}</FsusAlert>
            <ul class="recovery-code-grid" role="list">
              <li v-for="item in regenerated.length ? regenerated : recovery" :key="item"><code>{{ item }}</code></li>
            </ul>
            <FsusInlineActions class="security-inline-start">
              <FsusButton @click="hideRecoveryCodes">{{ t('account.message8') }}</FsusButton>
            </FsusInlineActions>
          </div>

          <div v-if="regenerateOpen" class="security-subpanel">
            <FsusAlert tone="warning">{{ t('account.message10') }}</FsusAlert>
            <form class="security-form" @submit.prevent="regenerate">
              <div class="security-field">
                <FsusFormItem>
                  <label for="regenerate-mfa-code">{{ t('account.message11') }}</label>
                  <FsusInput v-bind="regenerateInputAttrs" :model-value="regenerateCode" @update:model-value="value => regenerateCode = String(value)" type="password" autocomplete="one-time-code" :disabled="busy" />
                </FsusFormItem>
              </div>
              <FsusInlineActions class="security-inline-start">
                <FsusButton variant="primary" native-type="submit" :loading="busy" :disabled="!validMfaFactor(regenerateCode)">{{ t('account.message12') }}</FsusButton>
                <FsusButton :disabled="busy" @click="closeRegeneration">{{ t('account.message13') }}</FsusButton>
              </FsusInlineActions>
            </form>
          </div>

          <div class="security-disable-block">
            <div class="security-subpanel-head">
              <h3 id="disable-mfa-heading" class="security-subpanel-title">{{ t('account.mfaDangerTitle') }}</h3>
              <p id="disable-mfa-hint" class="security-subpanel-copy">{{ t('account.mfaDisableSummary') }}</p>
            </div>
            <form class="security-inline-form" aria-labelledby="disable-mfa-heading" @submit.prevent="disable">
              <FsusFormItem class="security-field">
                <label for="disable-mfa-code">{{ t('account.message14') }}</label>
                <div class="security-inline-row">
                  <FsusInput v-bind="disableInputAttrs" :model-value="code" @update:model-value="value => code = String(value)" autocomplete="one-time-code" :disabled="busy" />
                  <FsusButton variant="default" tone="danger" native-type="submit" :loading="busy" :disabled="!validMfaFactor(code)">{{ t('account.message15') }}</FsusButton>
                </div>
              </FsusFormItem>
            </form>
          </div>
        </template>

        <div v-else-if="setup" class="security-subpanel">
          <p class="security-hint">{{ t('account.message16') }}</p>
          <FsusCopyableDetail v-bind="{ 'data-testid': 'mfa-seed' }" :value="setup.seed" />
          <form class="security-form" @submit.prevent="verify">
            <div class="security-field">
              <FsusFormItem>
                <label for="setup-mfa-code">{{ t('account.message17') }}</label>
                <FsusInput v-bind="setupInputAttrs" :model-value="code" @update:model-value="value => code = String(value)" autocomplete="one-time-code" :disabled="busy" />
              </FsusFormItem>
            </div>
            <FsusInlineActions class="security-inline-start">
              <FsusButton variant="primary" native-type="submit" :loading="busy" :disabled="!/^\d{6}$/.test(code.trim())">{{ t('account.message18') }}</FsusButton>
              <FsusButton :disabled="busy" @click="setup = null; code = ''">{{ t('account.message19') }}</FsusButton>
            </FsusInlineActions>
          </form>
        </div>

        <p v-else-if="!profile && !error" class="security-muted">{{ t('account.message21') }}</p>
      </SecuritySectionCard>

      <SitePasskeys />
      <SitePqDeviceKeys />
      <SiteRecoveryKey />
      <SiteSessions />
    </div>
  </main>
</template>

<style scoped lang="scss">
@use '../security-panels' as panels;
@use '../shared-fields' as fields;
.account-security { display: grid; align-content: start; gap: var(--fsus-space-5); min-inline-size: 0; }
.account-page-header { margin-block-end: 0; }
.account-security-sections { display: grid; gap: var(--fsus-space-4); min-inline-size: 0; }
.security-empty-surface { max-inline-size: 38rem; border: 1px solid var(--fsus-color-border-lighter); border-radius: var(--fsus-radius-panel, 12px); background: var(--fsus-color-surface-base); padding: var(--fsus-space-5); }
.security-signed-out, .security-hint, .security-muted { margin: 0; font-size: var(--fsus-typography-caption-md-size); line-height: 1.6; color: var(--fsus-color-text-muted); }
.security-login-link { color: var(--fsus-scholarly-blue); font-weight: 500; text-decoration: none; }
.security-login-link:hover { text-decoration: underline; text-underline-offset: 4px; }
@include panels.surface('.security-subpanel', '.security-disable-block');
.security-subpanel + .security-disable-block { padding-block-start: var(--fsus-space-3); border-block-start: 1px solid var(--fsus-color-border-lighter); }
@include panels.headings('.security-subpanel');
.recovery-code-grid { display: grid; grid-template-columns: repeat(auto-fit, minmax(14rem, 1fr)); gap: var(--fsus-space-2); margin: 0; padding: 0; list-style: none; }
.recovery-code-grid li { padding: 8px 10px; border: 1px solid var(--fsus-color-border-lighter); border-radius: var(--fsus-radius-control, 6px); background: var(--fsus-color-surface-base); font-family: var(--fsus-typography-family-monospace); font-size: var(--fsus-typography-caption-md-size); font-variant-numeric: tabular-nums; overflow-wrap: anywhere; user-select: all; }
.security-form { display: grid; gap: var(--fsus-space-3); max-inline-size: 28rem; }
.security-inline-form { display: grid; gap: var(--fsus-space-2); max-inline-size: 32rem; }
.security-field { @include fields.account-field; }
.security-field label { @include fields.account-label; }
.security-inline-row { display: grid; grid-template-columns: minmax(0, 1fr) auto; align-items: safe center; gap: var(--fsus-space-2); }
.security-inline-start { justify-content: flex-start; }
@media (max-width: 30rem) { .security-inline-row { grid-template-columns: minmax(0, 1fr); } }
</style>
