<script setup lang="ts">
import { onMounted, onUnmounted, ref } from 'vue'
import { RouterLink } from 'vue-router'
import { FsusAlert, FsusButton, FsusCheckbox } from '@ozwasyd/fsusui'
import { readerRegistrationAvailable, registerReaderPasskey } from '../../../Contracts/reader-registration'
import { t, type MessageKey } from '../siteLocale'
import { readInitialRegisterState } from '../workspacePreload'

const initialRegister = readInitialRegisterState()
const checking = ref(!initialRegister)
const available = ref(initialRegister?.available ?? false)
const agreed = ref(false)
const busy = ref(false)
const registered = ref(false)
const failure = ref<MessageKey | ''>('')
const lifetime = new AbortController()
onUnmounted(() => lifetime.abort())

async function checkAvailability() {
  if (busy.value || lifetime.signal.aborted) return
  checking.value = true
  available.value = false
  failure.value = ''
  try {
    const enabled = await readerRegistrationAvailable(lifetime.signal)
    if (!lifetime.signal.aborted) available.value = enabled
  } catch {
    if (!lifetime.signal.aborted) failure.value = 'readerRegistration.checkFailed'
  } finally {
    if (!lifetime.signal.aborted) checking.value = false
  }
}

async function register() {
  if (checking.value || !available.value || !agreed.value || busy.value || registered.value || lifetime.signal.aborted) return
  busy.value = true
  failure.value = ''
  try {
    await registerReaderPasskey(lifetime.signal)
    if (!lifetime.signal.aborted) registered.value = true
  } catch (error) {
    if (!lifetime.signal.aborted) failure.value = error instanceof DOMException && error.name === 'NotAllowedError'
      ? 'readerRegistration.cancelled' : 'readerRegistration.failed'
  } finally {
    if (!lifetime.signal.aborted) busy.value = false
  }
}

onMounted(() => {
  if (!initialRegister) void checkAvailability()
})
</script>

<template>
  <div class="auth-heading">
    <h1>{{ t('page.register') }}</h1>
    <p>{{ t('readerRegistration.subtitle') }}</p>
    <p v-if="!registered && available" class="register-scope-note">{{ t('readerRegistration.readerOnly') }}</p>
  </div>
  <div v-if="registered" class="auth-form register-state" role="status">
    <FsusAlert :title="t('readerRegistration.created')" tone="success" :closable="false" show-icon />
    <RouterLink class="register-next-link" to="/login">{{ t('readerRegistration.login') }}</RouterLink>
  </div>
  <div v-else-if="checking" class="auth-form register-state" role="status">
    <p class="auth-secondary-hint">{{ t('readerRegistration.checking') }}</p>
  </div>
  <div v-else-if="!available" class="auth-form register-state">
    <FsusAlert v-if="failure" :title="t(failure)" tone="danger" :closable="false" show-icon />
    <p v-else class="auth-secondary-hint" role="status">{{ t('readerRegistration.unavailable') }}</p>
    <div class="auth-secondary-actions">
      <FsusButton native-type="button" @click="checkAvailability">{{ t('readerRegistration.checkAgain') }}</FsusButton>
    </div>
  </div>
  <form v-else class="auth-form register-form" @submit.prevent="register">
    <div class="register-consent-block">
      <FsusCheckbox :model-value="agreed" :disabled="busy" @update:model-value="agreed = $event === true">
        {{ t('readerRegistration.consent') }}
      </FsusCheckbox>
      <RouterLink class="register-guidelines-link" to="/guidelines" target="_blank" rel="noopener noreferrer">
        {{ t('readerRegistration.guidelines') }}
      </RouterLink>
    </div>
    <FsusAlert v-if="failure" :title="t(failure)" tone="danger" :closable="false" show-icon />
    <FsusButton variant="primary" native-type="submit" size="lg" :loading="busy" :disabled="!agreed || busy">
      {{ t('readerRegistration.create') }}
    </FsusButton>
  </form>
  <div v-if="!registered" class="auth-footer register-footer">
    <RouterLink to="/login">{{ t('readerRegistration.existingAccount') }}</RouterLink>
  </div>
</template>

<style scoped>
.register-scope-note { font-size: var(--fsus-typography-caption-md-size); }
.register-form { gap: 1.25rem; }
.register-consent-block { display: grid; gap: .25rem; }
.register-guidelines-link { justify-self: start; margin-inline-start: 1.5rem; display: inline-flex; align-items: center; min-block-size: 32px; font-size: var(--fsus-typography-caption-md-size); color: var(--fsus-color-text-muted); text-decoration: underline; text-decoration-color: var(--fsus-color-border-subtle); text-underline-offset: 4px; }
.register-guidelines-link:hover, .register-guidelines-link:focus-visible { color: var(--fsus-color-text-primary); text-decoration-color: currentColor; }
.register-next-link { justify-self: start; display: inline-flex; align-items: center; min-block-size: 44px; font-weight: 500; color: var(--fsus-color-action-primary); text-decoration: none; }
.register-next-link:hover, .register-next-link:focus-visible { text-decoration: underline; text-underline-offset: 4px; }
.register-footer { display: flex; flex-wrap: wrap; align-items: center; }
.register-footer a { display: inline-flex; align-items: center; min-block-size: 44px; font-size: var(--fsus-typography-caption-md-size); color: var(--fsus-color-text-muted); text-decoration: none; }
.register-footer a:hover, .register-footer a:focus-visible { color: var(--fsus-color-text-primary); text-decoration: underline; text-underline-offset: 4px; }
</style>
