<script setup lang="ts">
import type { HTMLAttributes } from 'vue'
import { onMounted, reactive, ref, shallowRef } from 'vue'
import {
  FsusAlert, FsusButton, FsusEmptyState, FsusInlineActions, FsusInput,
  FsusKeyValueGrid, FsusKeyValueItem, FsusResourceList, FsusResourceListItem,
  FsusSettingsSection, FsusSkeleton, FsusTag,
} from '@ozwasyd/fsusui'
import {
  v3ZkCommentsApi,
  type V3AnonGovernanceStatus, type V3AnonNullifierRecord,
} from '../../../Contracts/v3-zk-comments'
import { t, type MessageKey } from '../siteLocale'
import { isAdminSessionLost, useAdminRequests } from './adminSessionClear'

const props = defineProps<{ sessionSignal: AbortSignal }>()
const emit = defineEmits<{ 'session-lost': [error: unknown] }>()

const loading = ref(false)
const actionBusy = ref(false)
const error = ref<MessageKey | ''>('')
const notice = ref('')

const status = shallowRef<V3AnonGovernanceStatus | null>(null)
const nullifiers = shallowRef<readonly V3AnonNullifierRecord[]>([])
const blockForm = reactive({ nullifierHash: '', epoch: '1', reason: 'abuse' })
const revokeForm = reactive({ credentialHash: '', epoch: '1' })

const requests = useAdminRequests(() => props.sessionSignal, () => {
  status.value = null
  nullifiers.value = []
})

function handleError(cause: unknown, fallbackKey: MessageKey) {
  if (isAdminSessionLost(cause)) {
    emit('session-lost', cause)
    return
  }
  error.value = fallbackKey
}

async function loadAll() {
  if (props.sessionSignal.aborted) return
  const req = requests.start()
  loading.value = true
  error.value = ''
  try {
    const [st, nl] = await Promise.all([
      v3ZkCommentsApi.governanceStatus(req.signal),
      v3ZkCommentsApi.listNullifiers(req.signal),
    ])
    if (!req.isCurrent() || req.signal.aborted) return
    status.value = st
    nullifiers.value = nl.nullifiers
  } catch (cause) {
    if (!req.signal.aborted) handleError(cause, 'admin.v3.loadFailed')
  } finally {
    if (req.finish()) loading.value = false
  }
}

async function blockNullifier(hash: string, epoch: number, reason: string) {
  if (actionBusy.value || !hash.trim()) return
  const signal = requests.signal()
  actionBusy.value = true
  error.value = ''
  notice.value = ''
  try {
    await v3ZkCommentsApi.blockNullifier(hash.trim(), epoch, reason.trim() || 'admin-block', signal)
    if (!signal.aborted) {
      notice.value = t('admin.v3.saved')
      blockForm.nullifierHash = ''
      await loadAll()
    }
  } catch (cause) {
    if (!signal.aborted) handleError(cause, 'admin.v3.actionFailed')
  } finally {
    actionBusy.value = false
  }
}

async function revokeCredential() {
  if (actionBusy.value || !revokeForm.credentialHash.trim()) return
  const signal = requests.signal()
  actionBusy.value = true
  error.value = ''
  notice.value = ''
  try {
    const res = await v3ZkCommentsApi.revokeCredential(
      revokeForm.credentialHash.trim(),
      Number(revokeForm.epoch) || 1,
      signal,
    )
    if (!signal.aborted) {
      notice.value = `v${res.revocationVersion} (${res.revocationRoot.slice(0, 14)})`
      revokeForm.credentialHash = ''
      await loadAll()
    }
  } catch (cause) {
    if (!signal.aborted) handleError(cause, 'admin.v3.actionFailed')
  } finally {
    actionBusy.value = false
  }
}

onMounted(() => { void loadAll() })
</script>

<template>
  <div class="v3-anon-gov">
    <FsusAlert v-if="error" :title="t(error)" tone="danger" :closable="false" show-icon />
    <FsusAlert v-if="notice" :title="notice" tone="success" :closable="false" show-icon />

    <FsusSettingsSection v-bind="({ 'data-fsus-density': 'compact', 'aria-labelledby': 'v3-anon-gov-h' }) as HTMLAttributes">
      <header class="v3-section-header">
        <div>
          <h2 id="v3-anon-gov-h">{{ t('admin.v3.anon.title') }}</h2>
          <p>{{ t('admin.v3.anon.desc') }}</p>
        </div>
        <FsusButton native-type="button" variant="ghost" :loading="loading" @click="loadAll">{{ t('admin.v3.refresh') }}</FsusButton>
      </header>

      <FsusSkeleton v-if="loading && !status" :rows="2" animated />
      <FsusKeyValueGrid v-else-if="status" v-bind="({ 'data-fsus-density': 'compact' }) as HTMLAttributes">
        <FsusKeyValueItem label="PQ Issuer Key (ML-DSA-65)"><code>{{ status.activeKeyId }}</code></FsusKeyValueItem>
        <FsusKeyValueItem label="Nullifiers Total" :value="String(status.nullifierTotal)" />
        <FsusKeyValueItem label="Nullifiers Blocked" :value="String(status.nullifierBlocked)" />
        <FsusKeyValueItem label="Revocation Accumulator" :value="`v${status.revocationVersion}`" />
      </FsusKeyValueGrid>

      <div class="v3-two-col">
        <form class="v3-form" @submit.prevent="blockNullifier(blockForm.nullifierHash, Number(blockForm.epoch) || 1, blockForm.reason)">
          <div class="v3-field">
            <label for="v3-block-nul">Nullifier SHA-384 Hex</label>
            <FsusInput id="v3-block-nul" :model-value="blockForm.nullifierHash" @update:model-value="v => blockForm.nullifierHash = String(v)"  v-bind="{ minlength: '96', required: true }" />
          </div>
          <div class="v3-field-grid">
            <div class="v3-field">
              <label for="v3-block-epoch">Epoch</label>
              <FsusInput id="v3-block-epoch" :model-value="blockForm.epoch" @update:model-value="v => blockForm.epoch = String(v)"  v-bind="{ inputmode: 'numeric' }" />
            </div>
            <div class="v3-field">
              <label for="v3-block-reason">Reason</label>
              <FsusInput id="v3-block-reason" :model-value="blockForm.reason" @update:model-value="v => blockForm.reason = String(v)" />
            </div>
          </div>
          <FsusInlineActions v-bind="({ 'data-fsus-density': 'compact' }) as HTMLAttributes">
            <FsusButton native-type="submit" variant="danger" :loading="actionBusy">{{ t('admin.v3.anon.blockNullifier') }}</FsusButton>
          </FsusInlineActions>
        </form>

        <form class="v3-form" @submit.prevent="revokeCredential">
          <div class="v3-field">
            <label for="v3-rev-cred">Credential Hash</label>
            <FsusInput id="v3-rev-cred" :model-value="revokeForm.credentialHash" @update:model-value="v => revokeForm.credentialHash = String(v)"  v-bind="{ required: true }" />
          </div>
          <div class="v3-field">
            <label for="v3-rev-epoch">Epoch</label>
            <FsusInput id="v3-rev-epoch" :model-value="revokeForm.epoch" @update:model-value="v => revokeForm.epoch = String(v)"  v-bind="{ inputmode: 'numeric' }" />
          </div>
          <FsusInlineActions v-bind="({ 'data-fsus-density': 'compact' }) as HTMLAttributes">
            <FsusButton native-type="submit" variant="danger" :loading="actionBusy">{{ t('admin.v3.anon.revokeCred') }}</FsusButton>
          </FsusInlineActions>
        </form>
      </div>

      <FsusResourceList v-if="nullifiers.length">
        <FsusResourceListItem v-for="item in nullifiers" :key="`${item.epoch}-${item.nullifierHash}-${item.articleId}`">
          <div class="v3-row">
            <div class="v3-row-main">
              <code>{{ item.nullifierHash.slice(0, 28) }}…</code>
              <div class="v3-meta">
                <FsusTag size="sm" :tone="item.blocked ? 'danger' : 'success'">{{ item.blocked ? 'blocked' : 'active' }}</FsusTag>
                <span>epoch {{ item.epoch }}</span>
                <span>article #{{ item.articleId }}</span>
                <span v-if="item.commentId">comment #{{ item.commentId }}</span>
                <span v-if="item.blockReason">{{ item.blockReason }}</span>
              </div>
            </div>
            <FsusButton
              v-if="!item.blocked"
              native-type="button"
              variant="ghost"
              :disabled="actionBusy"
              @click="blockNullifier(item.nullifierHash, item.epoch, 'admin-block')"
            >
              {{ t('admin.v3.anon.blockNullifier') }}
            </FsusButton>
          </div>
        </FsusResourceListItem>
      </FsusResourceList>
      <FsusEmptyState v-else :title="t('admin.v3.empty')" />
    </FsusSettingsSection>
  </div>
</template>

<style scoped>
.v3-anon-gov, .v3-form { display: grid; gap: var(--fsus-space-4); min-width: 0; }
.v3-section-header { display: flex; flex-wrap: wrap; align-items: flex-start; justify-content: space-between; gap: var(--fsus-space-3); }
.v3-section-header h2 { margin: 0; font-size: var(--fsus-typography-heading-sm-size); }
.v3-section-header p { margin: var(--fsus-space-1) 0 0; color: var(--fsus-color-text-quiet); font-size: var(--fsus-typography-caption-md-size); }
.v3-two-col { display: grid; gap: var(--fsus-space-4); grid-template-columns: repeat(auto-fit, minmax(min(100%, 18rem), 1fr)); }
.v3-field-grid { display: grid; gap: var(--fsus-space-3); grid-template-columns: repeat(auto-fit, minmax(min(100%, 8rem), 1fr)); }
.v3-field { display: grid; gap: var(--fsus-space-1); min-width: 0; }
.v3-field label { font-size: var(--fsus-typography-caption-md-size); font-weight: 500; color: var(--fsus-color-text-primary); }
.v3-row { display: flex; flex-wrap: wrap; align-items: center; justify-content: space-between; gap: var(--fsus-space-2); width: 100%; }
.v3-row-main { display: grid; gap: var(--fsus-space-1); min-width: 0; }
.v3-meta { display: flex; flex-wrap: wrap; align-items: center; gap: var(--fsus-space-2); color: var(--fsus-color-text-quiet); font-size: var(--fsus-typography-caption-md-size); }
</style>
