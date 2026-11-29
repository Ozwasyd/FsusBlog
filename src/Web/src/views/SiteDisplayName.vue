<script setup lang="ts">
import { computed, onUnmounted, ref, watch, type InputHTMLAttributes } from 'vue'
import { FsusAlert, FsusButton, FsusFormItem, FsusInput, FsusSkeleton } from '@ozwasyd/fsusui'
import { ApiError } from '../../../Contracts/client'
import { readSiteDisplayName, updateSiteDisplayName, validSiteDisplayName } from '../../../Contracts/site-display-name'
import { WireLimits } from '../../../Contracts/wire.generated'
import SecuritySectionCard from '../components/SecuritySectionCard.vue'
import { useDelayedBusy } from '../delayedBusy'
import { currentSession, identityEpoch } from '../session'
import { t, type MessageKey } from '../siteLocale'

const savedName = ref<string | null>(null)
const draft = ref('')
const loading = ref(false)
const saving = ref(false)
const touched = ref(false)
const failure = ref<MessageKey | ''>('')
const notice = ref<MessageKey | ''>('')
let operation: AbortController | undefined

const showSkeleton = useDelayedBusy(() => loading.value && savedName.value === null)
const trimmed = computed(() => draft.value.trim())
const isValid = computed(() => validSiteDisplayName(trimmed.value))
const showValidation = computed(() => touched.value && trimmed.value.length > 0 && !isValid.value)
const displayNameInputAttrs = computed(() => ({
  id: 'site-display-name-input', maxlength: WireLimits.SiteDisplayNameChars, autocomplete: 'nickname', enterkeyhint: 'done',
  'aria-describedby': 'site-display-name-hint', 'aria-invalid': showValidation.value ? 'true' : undefined,
} satisfies InputHTMLAttributes))
const isDirty = computed(() => savedName.value !== null && trimmed.value !== savedName.value)
const canSave = computed(() => !loading.value && !saving.value && isDirty.value && isValid.value)

function reset() {
  operation?.abort()
  operation = undefined
  savedName.value = null
  draft.value = ''
  loading.value = false
  saving.value = false
  touched.value = false
  failure.value = ''
  notice.value = ''
}

async function load() {
  const id = currentSession.value?.siteSessionId
  if (!id) return
  operation?.abort()
  const epoch = identityEpoch.value
  const request = new AbortController()
  operation = request
  loading.value = true
  failure.value = ''
  const isCurrent = () => !request.signal.aborted && epoch === identityEpoch.value
  try {
    const name = await readSiteDisplayName(id, request.signal)
    if (!isCurrent()) return
    savedName.value = name
    draft.value = name
  } catch (error) {
    if (!isCurrent()) return
    failure.value = error instanceof ApiError && (error.status === 401 || error.status === 409)
      ? 'account.displayNameSessionChanged'
      : 'account.displayNameLoadFailed'
  } finally {
    if (operation === request) {
      operation = undefined
      loading.value = false
    }
  }
}

async function save() {
  const id = currentSession.value?.siteSessionId
  if (!id || !canSave.value) return
  touched.value = true
  const epoch = identityEpoch.value
  const request = new AbortController()
  operation = request
  saving.value = true
  failure.value = ''
  notice.value = ''
  const isCurrent = () => !request.signal.aborted && epoch === identityEpoch.value
  try {
    const updated = await updateSiteDisplayName(id, trimmed.value, request.signal)
    if (!isCurrent()) return
    savedName.value = updated
    draft.value = updated
    touched.value = false
    notice.value = 'account.displayNameSaved'
  } catch (error) {
    if (!isCurrent()) return
    if (error instanceof ApiError && (error.status === 401 || error.status === 409))
      failure.value = 'account.displayNameSessionChanged'
    else if (error instanceof ApiError && error.status === 400)
      failure.value = 'account.displayNameInvalid'
    else
      failure.value = 'account.displayNameSaveFailed'
  } finally {
    if (operation === request) {
      operation = undefined
      saving.value = false
    }
  }
}

onUnmounted(() => operation?.abort())
watch(identityEpoch, () => {
  reset()
  void load()
}, { immediate: true, flush: 'sync' })
</script>

<template>
  <SecuritySectionCard v-if="currentSession?.siteSessionId" heading-id="site-display-name-heading"
    :title="t('account.displayNameTitle')" :description="t('account.displayNameSummary')"
    :has-body="Boolean(failure || notice || showSkeleton || savedName !== null)">
    <FsusAlert v-if="failure" :title="t(failure)" tone="danger" :closable="false" show-icon />
    <p v-if="notice" class="display-name-notice" role="status">{{ t(notice) }}</p>
    <FsusSkeleton v-if="showSkeleton" :rows="1" animated />
    <form v-else-if="savedName !== null" class="display-name-form" @submit.prevent="save">
      <FsusFormItem class="display-name-field">
        <label for="site-display-name-input">{{ t('account.displayNameLabel') }}</label>
        <div class="display-name-row">
          <FsusInput v-bind="displayNameInputAttrs" :model-value="draft" @update:model-value="value => draft = String(value)" :placeholder="t('account.displayNamePlaceholder')" :disabled="saving"
            @input="notice = ''; failure = ''" @blur="touched = true" />
          <FsusButton variant="primary" native-type="submit" :loading="saving" :disabled="!canSave">{{ t('account.displayNameSave') }}</FsusButton>
        </div>
        <p id="site-display-name-hint" :class="showValidation ? 'display-name-validation' : 'display-name-hint'">
          {{ t(showValidation ? 'account.displayNameInvalid' : 'account.displayNameHint') }}
        </p>
      </FsusFormItem>
    </form>
  </SecuritySectionCard>
</template>

<style scoped>
.display-name-notice { margin: 0; padding: 8px 12px; border: 1px solid color-mix(in srgb, var(--fsus-component-link-success-color) 26%, var(--fsus-color-border-lighter)); border-radius: var(--fsus-radius-control, 6px); background: color-mix(in srgb, var(--fsus-component-link-success-color) 7%, var(--fsus-color-surface-base)); color: var(--fsus-component-link-success-color); font-size: var(--fsus-typography-caption-md-size); line-height: 1.5; }
.display-name-form { display: grid; gap: var(--fsus-space-3); max-inline-size: 32rem; }
.display-name-field { display: grid; gap: 6px; }
.display-name-field label { color: var(--fsus-color-text-primary); font-size: var(--fsus-typography-caption-md-size); font-weight: 500; }
.display-name-row { display: grid; grid-template-columns: minmax(0, 1fr) auto; align-items: safe center; gap: var(--fsus-space-2); }
.display-name-hint, .display-name-validation { margin: 0; font-size: var(--fsus-typography-caption-md-size); line-height: 1.5; }
.display-name-hint { color: var(--fsus-color-text-muted); }
.display-name-validation { color: var(--fsus-color-status-danger); }
@media (max-width: 30rem) { .display-name-row { grid-template-columns: minmax(0, 1fr); } }
</style>
