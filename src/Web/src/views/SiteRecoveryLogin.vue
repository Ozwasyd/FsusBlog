<script setup lang="ts">
import { t, type MessageKey } from '../siteLocale'
import { computed, onMounted, onUnmounted, ref, watch, type InputHTMLAttributes } from 'vue'
import { FsusAlert, FsusButton, FsusTransition, FsusFormItem, FsusInput } from '@ozwasyd/fsusui'
import { ApiError } from '../../../Contracts/aeds'
import {
  beginSitePasskeyReplacement,
  completeSitePasskeyReplacement,
  siteRecoveryAvailable,
  validSiteRecoveryKey,
  verifySiteRecoveryKey,
} from '../../../Contracts/recovery-key'
import { identityEpoch } from '../session'

const recoveryLoginInputAttrs = {
  id: 'site-recovery-login-key', autocorrect: 'off', autocapitalize: 'none', spellcheck: false,
} satisfies InputHTMLAttributes

const props = withDefaults(defineProps<{ disabled: boolean; hideTrigger?: boolean; initialAvailable?: boolean }>(), {
  hideTrigger: false,
  initialAvailable: undefined,
})
const emit = defineEmits<{
  busy: [value: boolean]
  available: [value: boolean]
  open: [value: boolean]
}>()
const available = ref(props.initialAvailable ?? false)
const stage = ref<'closed' | 'key' | 'verified' | 'complete' | 'finished'>('closed')
const key = ref('')
const keyValid = computed(() => validSiteRecoveryKey(key.value.trim()))
const busy = ref(false)
const failure = ref<MessageKey | ''>('')
const lifetime = new AbortController()
let operation: AbortController | undefined
let attestation: Uint8Array<ArrayBuffer> | undefined

watch(stage, value => emit('open', value !== 'closed' && value !== 'finished'), { flush: 'sync' })

function setBusy(value: boolean) {
  busy.value = value
  emit('busy', value)
}

function dropAttestation() {
  attestation?.fill(0)
  attestation = undefined
}

function openRecovery() {
  if (!available.value || props.disabled || busy.value) return
  failure.value = ''
  stage.value = 'key'
}

function clearRecovery() {
  operation?.abort()
  operation = undefined
  key.value = ''
  dropAttestation()
  stage.value = 'closed'
  failure.value = ''
  setBusy(false)
}

defineExpose({ openRecovery, clearRecovery })

watch(identityEpoch, clearRecovery, { flush: 'sync' })
onMounted(async () => {
  window.addEventListener('pagehide', clearRecovery)
  if (props.initialAvailable !== undefined) {
    emit('available', props.initialAvailable)
    return
  }
  try {
    const enabled = await siteRecoveryAvailable(lifetime.signal)
    if (!lifetime.signal.aborted) {
      available.value = enabled
      emit('available', enabled)
    }
  } catch {
    // Recovery is opt-in. Keep the existing login controls available if the check fails.
  }
})
onUnmounted(() => {
  lifetime.abort()
  window.removeEventListener('pagehide', clearRecovery)
  clearRecovery()
})

function canRetryCompletion(error: unknown) {
  return !(error instanceof ApiError) || error.status >= 500 || error.status === 408 || error.status === 429
}

async function replacePasskey() {
  if (stage.value === 'closed' || stage.value === 'finished' || props.disabled || busy.value ||
      (stage.value === 'key' && !keyValid.value)) return
  const attempt = new AbortController()
  const signal = attempt.signal
  operation = attempt
  failure.value = ''
  setBusy(true)
  try {
    if (stage.value === 'key') {
      const typed = key.value.trim()
      key.value = ''
      await verifySiteRecoveryKey(typed, signal)
      if (signal.aborted) return
      stage.value = 'verified'
    }
    if (stage.value === 'verified') {
      const created = await beginSitePasskeyReplacement(signal)
      if (signal.aborted) {
        created.fill(0)
        return
      }
      attestation = created
      stage.value = 'complete'
    }
    if (!attestation) return
    await completeSitePasskeyReplacement(attestation, signal)
    if (signal.aborted) return
    dropAttestation()
    stage.value = 'finished'
  } catch (error) {
    if (signal.aborted) return
    if (stage.value === 'complete' && canRetryCompletion(error)) {
      failure.value = 'login.recovery.unconfirmed'
    } else if (stage.value === 'verified' && !(error instanceof ApiError && [401, 403, 404, 410].includes(error.status))) {
      failure.value = 'login.recovery.createFailed'
    } else {
      dropAttestation()
      stage.value = 'key'
      failure.value = 'login.recovery.failed'
    }
  } finally {
    if (operation === attempt) {
      operation = undefined
      setBusy(false)
    }
  }
}
</script>

<template>
  <section v-if="available" class="site-recovery-login"
    :class="{ 'is-embedded': hideTrigger }" :aria-label="t('login.recovery.label')">
    <FsusButton variant="ghost" v-if="!hideTrigger && stage === 'closed'" native-type="button" :disabled="disabled" @click="stage = 'key'">
      {{ t('login.recovery.open') }}
    </FsusButton>
    <FsusTransition preset="list-settle">
      <div v-if="stage !== 'closed'" class="auth-disclosure">
        <div class="auth-disclosure__inner">
          <FsusAlert v-if="stage === 'finished'" :title="t('login.recovery.finished')" tone="success" :closable="false" show-icon />
          <form v-else class="recovery-login-form auth-secondary-panel" @submit.prevent="replacePasskey">
            <p class="auth-secondary-hint">{{ t('login.recovery.explanation') }}</p>
            <div v-if="stage === 'key'" class="auth-secondary-field">
              <FsusFormItem>
                <label for="site-recovery-login-key">{{ t('login.recovery.key') }}</label>
                <FsusInput
                  v-bind="recoveryLoginInputAttrs"
                  :model-value="key"
                  @update:model-value="value => key = String(value)"
                  type="password"
                  autocomplete="off"
                  :disabled="busy || disabled"
                />
              </FsusFormItem>
            </div>
            <FsusAlert v-if="failure" :title="t(failure)" tone="danger" :closable="false" show-icon />
            <div class="auth-secondary-actions">
              <FsusButton variant="primary" native-type="submit" :loading="busy" :disabled="disabled || (stage === 'key' && !keyValid && !busy)">
                {{ t(stage === 'complete' && failure ? 'login.recovery.retry' : 'login.recovery.replace') }}
              </FsusButton>
              <FsusButton class="recovery-cancel" native-type="button" @click="clearRecovery">{{ t('login.recovery.cancel') }}</FsusButton>
            </div>
          </form>
        </div>
      </div>
    </FsusTransition>
  </section>
</template>

<style scoped>
.site-recovery-login { margin-block: 1.5rem; }
.site-recovery-login.is-embedded { margin-block: 0; }
.recovery-cancel { margin-inline-start: 0; }
</style>
