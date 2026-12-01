<script setup lang="ts">
import type { InputHTMLAttributes } from 'vue'
import type { HTMLAttributes } from 'vue'
import { t, type MessageKey } from '../siteLocale'
import { onMounted, ref, shallowRef } from 'vue'
import {
  FsusInput, FsusAlert, FsusButton, FsusCopyableDetail, FsusFormSection, FsusInlineActions,
  FsusKeyValueGrid, FsusKeyValueItem, FsusSettingsSection,
} from '@ozwasyd/fsusui'
import { ApiError } from '../../../Contracts/aeds'
import type { AdminSession } from '../../../Contracts/admin-identity'
import { readAdminRiskReadiness } from '../../../Contracts/admin-risk-readiness'
import { applyRootCommentPowPolicy, readRootCommentPowPolicy, validRootCommentPowSeconds } from '../../../Contracts/admin-root-comment-pow'
import { useDelayedBusy } from '../delayedBusy'
import { isAdminSessionLost, useAdminRequests } from './adminSessionClear'

const props = defineProps<{ session: AdminSession, sessionSignal: AbortSignal }>()
const emit = defineEmits<{ 'session-lost': [error: ApiError] }>()
const observation = shallowRef<Awaited<ReturnType<typeof readAdminRiskReadiness>>>()
const rootPolicy = shallowRef<Awaited<ReturnType<typeof readRootCommentPowPolicy>>>()
const seconds = ref('')
const busy = ref(false)
const checkLoading = useDelayedBusy(() => busy.value)
const error = ref<MessageKey | ''>('')

function clear() {
  observation.value = undefined
  rootPolicy.value = undefined
  seconds.value = ''
  busy.value = false
  error.value = ''
}

const requests = useAdminRequests(() => [props.session, props.sessionSignal] as const, clear)

async function check(force = true) {
  if (props.sessionSignal.aborted || (!force && busy.value)) return
  clear()
  const req = requests.start()
  busy.value = true
  try {
    const status = await readAdminRiskReadiness(props.session, req.signal)
    const policy = status.rootCommentPowPolicy ? await readRootCommentPowPolicy(props.session, req.signal) : undefined
    if (!req.signal.aborted) {
      observation.value = status
      rootPolicy.value = policy
      if (policy) seconds.value = String(policy.proofSeconds)
    }
  } catch (cause) {
    if (req.signal.aborted) return
    if (isAdminSessionLost(cause)) emit('session-lost', cause)
    else if (force || !(cause instanceof ApiError && cause.status === 403)) error.value = 'admin.riskCheckFailed'
  } finally {
    if (req.finish()) busy.value = false
  }
}

async function change(rollback: boolean) {
  const policy = rootPolicy.value
  const value = rollback ? policy?.previousSeconds : Number(seconds.value)
  if (!policy || value === undefined || !validRootCommentPowSeconds(value) || value === policy.proofSeconds ||
      props.sessionSignal.aborted || busy.value) return
  const req = requests.start()
  busy.value = true
  error.value = ''
  try {
    const saved = await applyRootCommentPowPolicy(props.session, {
      expectedGeneration: policy.generation, expectedDigest: policy.digest, proofSeconds: value, rollback,
    }, req.signal)
    if (!req.signal.aborted) {
      rootPolicy.value = saved
      seconds.value = String(saved.proofSeconds)
    }
  } catch (cause) {
    if (req.signal.aborted) return
    rootPolicy.value = undefined
    if (isAdminSessionLost(cause)) emit('session-lost', cause)
    else if (cause instanceof ApiError && cause.status === 409) error.value = 'admin.riskPolicyChanged'
    else error.value = 'admin.riskPolicyUnconfirmed'
  } finally {
    if (req.finish()) busy.value = false
  }
}

onMounted(() => { void check(false) })
const nativeInputAttrs = {
  seconds: { id: 'root-comment-proof-seconds', inputmode: 'numeric' },
} satisfies Record<string, InputHTMLAttributes>

</script>

<template>
  <FsusSettingsSection v-bind="({ 'aria-busy': busy, 'data-fsus-density': 'compact', 'aria-labelledby': 'admin-risk-controls-heading' }) as HTMLAttributes">
    <header class="risk-heading">
      <div>
        <h2 id="admin-risk-controls-heading">{{ t('admin.riskControls') }}</h2>
        <p>{{ t('admin.riskSummary') }}</p>
      </div>
      <FsusButton variant="ghost" :loading="checkLoading" @click="check(true)">{{ t('admin.checkRisk') }}</FsusButton>
    </header>
    <FsusAlert v-if="error" :title="t(error)" :closable="false" tone="danger" show-icon />
    <div aria-live="polite">
      <FsusKeyValueGrid v-if="observation" v-bind="({ 'data-fsus-density': 'compact' }) as HTMLAttributes">
        <FsusKeyValueItem :label="t('admin.publicCommentReads')" :value="t('admin.fixedConcurrency')" />
        <FsusKeyValueItem :label="t('admin.signedInRoots')" :value="observation.rootWriteMode === 1 ? t('admin.classicPowInstalled') : t('admin.routeNotInstalled')" />
        <FsusKeyValueItem :label="t('admin.signedInReplies')" :value="observation.replyWriteMode === 2 ? t('admin.replyTablePresent') : observation.replyWriteMode === 1 ? t('admin.replyTableAbsent') : t('admin.routeNotInstalled')" />
        <FsusKeyValueItem :label="t('admin.forwardedAddress')" :value="observation.forwardingMode === 1 ? t('admin.trustedLoopback') : t('admin.peerAddress')" />
        <FsusKeyValueItem :label="t('admin.dynamicRisk')" :value="t('admin.notInstalled')" />
        <FsusKeyValueItem :label="t('admin.strongAnonymous')" :value="t('admin.notInstalled')" />
      </FsusKeyValueGrid>
    </div>
    <FsusFormSection v-if="rootPolicy" v-bind="({ 'data-fsus-density': 'compact', 'aria-labelledby': 'admin-root-comment-proof-heading' }) as HTMLAttributes">
      <h3 id="admin-root-comment-proof-heading">{{ t('admin.rootProofPolicy') }}</h3>
      <p aria-live="polite">{{ t('admin.proofGeneration', { generation: rootPolicy.generation.toString(), seconds: rootPolicy.proofSeconds }) }}</p>
      <FsusCopyableDetail :key="rootPolicy.digest" class="policy-digest" :value="rootPolicy.digest"
        :copy-label="t('admin.copy')" :copied-label="t('admin.copied')" :copy-error-label="t('admin.copyFailed')" />
      <div class="risk-policy-field">
        <label for="root-comment-proof-seconds">{{ t('admin.proofLifetime') }}</label>
        <FsusInput v-bind="nativeInputAttrs.seconds" :model-value="seconds" @update:model-value="value => seconds = String(value)" :disabled="busy" />
      </div>
      <FsusInlineActions>
        <FsusButton variant="primary" :disabled="busy || !validRootCommentPowSeconds(Number(seconds)) || Number(seconds) === rootPolicy.proofSeconds" @click="change(false)">{{ t('admin.applyProofLifetime') }}</FsusButton>
        <FsusButton v-if="rootPolicy.previousSeconds > 0" :disabled="busy" @click="change(true)">{{ t('admin.restoreProofLifetime') }}</FsusButton>
      </FsusInlineActions>
    </FsusFormSection>
  </FsusSettingsSection>
</template>

<style scoped lang="scss">
@use '../shared-fields' as fields;
.risk-heading { display: flex; flex-wrap: wrap; align-items: flex-start; justify-content: space-between; gap: var(--fsus-space-3); margin-block-end: var(--fsus-space-4); }
.risk-heading > div { flex: 1 1 16rem; min-width: 0; }
.risk-heading h2 { margin: 0; font-size: var(--fsus-typography-heading-sm-size); }
.risk-heading p { margin: var(--fsus-space-1) 0 0; font-size: var(--fsus-typography-caption-md-size); color: var(--fsus-color-text-quiet); }
.risk-policy-field { display: grid; gap: 6px; max-width: 280px; }
.risk-policy-field label { @include fields.admin-label; }
.policy-digest { overflow-wrap: anywhere; }
</style>
