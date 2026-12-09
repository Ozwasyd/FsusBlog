<script setup lang="ts">
import type { HTMLAttributes } from 'vue'
import { computed, ref, watch } from 'vue'
import { FsusAlert, FsusButton, FsusFormItem, FsusInput, FsusRadioButton, FsusRadioGroup } from '@ozwasyd/fsusui'
import { t } from '../siteLocale'
import {
  removeAnonymousReceipt,
  updateAnonymousReceiptStatus,
  type StoredAnonymousReceipt,
} from './anonymousCommentSession'

const props = defineProps<{
  articleId: number
  receipts: readonly StoredAnonymousReceipt[]
}>()

const emit = defineEmits<{
  updated: [receipts: StoredAnonymousReceipt[]]
  published: []
}>()

const selectedId = ref<number>(props.receipts[0]?.commentId ?? 0)
const activePanel = ref<'none' | 'edit' | 'appeal' | 'delete'>('none')
const editBody = ref('')
const appealReason = ref('')
const busy = ref(false)
const statusText = ref('')
const errorText = ref('')
const copied = ref(false)

const activeReceipt = computed(() =>
  props.receipts.find(item => item.commentId === selectedId.value) ?? props.receipts[0] ?? null,
)

watch(() => props.receipts, list => {
  if (!list.length) {
    selectedId.value = 0
    activePanel.value = 'none'
    return
  }
  if (!list.some(item => item.commentId === selectedId.value)) {
    selectedId.value = list[0]!.commentId
    activePanel.value = 'none'
    statusText.value = ''
    errorText.value = ''
  }
}, { immediate: true })

function selectReceipt(value: string | number | boolean) {
  const id = Number(value)
  if (!Number.isInteger(id) || id <= 0) return
  selectedId.value = id
  activePanel.value = 'none'
  statusText.value = ''
  errorText.value = ''
  copied.value = false
}

function statusLabel(status: number, deleted = false): string {
  if (deleted) return t('comment.anon.statusDeleted')
  if (status === 1) return t('comment.anon.statusApproved')
  if (status === 2) return t('comment.anon.statusRejected')
  return t('comment.anon.statusPending')
}

function togglePanel(panel: 'edit' | 'appeal' | 'delete') {
  errorText.value = ''
  statusText.value = ''
  activePanel.value = activePanel.value === panel ? 'none' : panel
}

async function copyKeyBackup() {
  const active = activeReceipt.value
  if (!active || !navigator.clipboard?.writeText) return
  try {
    await navigator.clipboard.writeText(JSON.stringify({
      articleId: active.articleId,
      commentId: active.commentId,
      ...active.keypair,
    }))
    copied.value = true
    window.setTimeout(() => { copied.value = false }, 2500)
  } catch {
    errorText.value = t('comment.anon.copyFailed')
  }
}

async function runMgmtAction(purpose: 'status' | 'edit' | 'delete' | 'appeal') {
  const active = activeReceipt.value
  if (busy.value || !active) return
  busy.value = true
  errorText.value = ''
  statusText.value = ''
  try {
    const { signAnonMgmtChallenge, v3ZkCommentsApi } = await import('../../contracts/v3-zk-comments')
    const cid = active.commentId
    const ch = await v3ZkCommentsApi.mgmtChallenge(cid, purpose)
    if (purpose === 'status') {
      const sig = await signAnonMgmtChallenge(active.keypair.seedB64, cid, ch.nonce, 'status')
      const res = await v3ZkCommentsApi.mgmtStatus(cid, ch.nonce, sig)
      statusText.value = t('comment.anon.mgmtStatus', {
        id: res.commentId,
        status: statusLabel(res.moderationStatus, res.deleted),
        version: res.version,
      })
      if (res.deleted) {
        emit('updated', removeAnonymousReceipt(props.articleId, cid))
      } else {
        emit('updated', updateAnonymousReceiptStatus(props.articleId, cid, res.moderationStatus))
        if (res.moderationStatus === 1 && active.moderationStatus !== 1) emit('published')
      }
    } else if (purpose === 'edit' && editBody.value.trim()) {
      const text = editBody.value.trim()
      const sig = await signAnonMgmtChallenge(active.keypair.seedB64, cid, ch.nonce, text)
      await v3ZkCommentsApi.mgmtEdit(cid, ch.nonce, sig, text)
      editBody.value = ''
      activePanel.value = 'none'
      statusText.value = t('comment.editSubmitted')
      emit('updated', updateAnonymousReceiptStatus(props.articleId, cid, 0))
    } else if (purpose === 'delete') {
      const sig = await signAnonMgmtChallenge(active.keypair.seedB64, cid, ch.nonce, 'delete')
      await v3ZkCommentsApi.mgmtDelete(cid, ch.nonce, sig)
      activePanel.value = 'none'
      emit('updated', removeAnonymousReceipt(props.articleId, cid))
      emit('published')
    } else if (purpose === 'appeal' && appealReason.value.trim().length >= 10) {
      const reason = appealReason.value.trim()
      const sig = await signAnonMgmtChallenge(active.keypair.seedB64, cid, ch.nonce, reason)
      await v3ZkCommentsApi.mgmtAppeal(cid, ch.nonce, sig, reason)
      appealReason.value = ''
      activePanel.value = 'none'
      statusText.value = t('comment.confirmed')
    }
  } catch {
    errorText.value = t('comment.anon.failed')
  } finally {
    busy.value = false
  }
}

const summaryText = computed(() =>
  props.receipts.length === 1 && activeReceipt.value
    ? t('comment.anon.manageOne', { id: activeReceipt.value.commentId })
    : t('comment.anon.manageMany', { count: props.receipts.length }),
)
</script>

<template>
  <details v-if="activeReceipt" class="anon-receipts">
    <summary class="anon-receipts-summary">{{ summaryText }}</summary>
    <div class="anon-receipts-body">
      <div v-if="receipts.length > 1" class="anon-receipts-picker">
        <FsusRadioGroup
          :model-value="activeReceipt.commentId"
          size="sm"
          name="anon-receipt-picker"
          :disabled="busy"
          v-bind="({ 'aria-label': t('comment.anon.mgmtCommentId') }) as HTMLAttributes"
          @update:model-value="selectReceipt"
        >
          <FsusRadioButton v-for="item in receipts" :key="item.commentId" :value="item.commentId">
            #{{ item.commentId }}
          </FsusRadioButton>
        </FsusRadioGroup>
      </div>

      <p class="anon-receipts-meta">
        {{ t('comment.anon.mgmtCurrent', { id: activeReceipt.commentId, status: statusLabel(activeReceipt.moderationStatus) }) }}
      </p>

      <div class="anon-receipts-actions">
        <FsusButton native-type="button" variant="ghost" size="sm" :loading="busy" @click="runMgmtAction('status')">
          {{ t('comment.anon.checkStatus') }}
        </FsusButton>
        <FsusButton native-type="button" variant="ghost" size="sm" :disabled="busy" @click="togglePanel('edit')">
          {{ t('comment.anon.editAction') }}
        </FsusButton>
        <FsusButton native-type="button" variant="ghost" size="sm" :disabled="busy" @click="togglePanel('appeal')">
          {{ t('comment.anon.appeal') }}
        </FsusButton>
        <FsusButton native-type="button" variant="danger" size="sm" :disabled="busy" @click="togglePanel('delete')">
          {{ t('comment.anon.delete') }}
        </FsusButton>
      </div>

      <p v-if="statusText" class="anon-receipts-status" role="status">{{ statusText }}</p>
      <FsusAlert v-if="errorText" :title="errorText" tone="danger" :closable="false" :show-icon="false" />

      <div v-if="activePanel === 'edit'" class="anon-receipts-subform">
        <FsusFormItem :label="t('comment.editedInput')">
          <FsusInput
            :model-value="editBody"
            type="textarea"
            :placeholder="t('comment.anon.editPlaceholder')"
            v-bind="{ rows: 3, maxlength: 1000 }"
            :disabled="busy"
            @update:model-value="value => editBody = String(value)"
          />
        </FsusFormItem>
        <div class="anon-receipts-actions">
          <FsusButton native-type="button" variant="primary" size="sm" :loading="busy" :disabled="!editBody.trim()" @click="runMgmtAction('edit')">
            {{ t('comment.anon.edit') }}
          </FsusButton>
          <FsusButton native-type="button" variant="ghost" size="sm" :disabled="busy" @click="activePanel = 'none'">
            {{ t('comment.cancel') }}
          </FsusButton>
        </div>
      </div>

      <div v-else-if="activePanel === 'appeal'" class="anon-receipts-subform">
        <FsusFormItem :label="t('comment.anon.appeal')">
          <FsusInput
            :model-value="appealReason"
            :placeholder="t('comment.anon.appealPlaceholder')"
            :maxlength="500"
            :disabled="busy"
            @update:model-value="value => appealReason = String(value)"
          />
        </FsusFormItem>
        <div class="anon-receipts-actions">
          <FsusButton native-type="button" variant="primary" size="sm" :loading="busy" :disabled="appealReason.trim().length < 10" @click="runMgmtAction('appeal')">
            {{ t('comment.anon.appeal') }}
          </FsusButton>
          <FsusButton native-type="button" variant="ghost" size="sm" :disabled="busy" @click="activePanel = 'none'">
            {{ t('comment.cancel') }}
          </FsusButton>
        </div>
      </div>

      <div v-else-if="activePanel === 'delete'" class="anon-receipts-subform">
        <p class="anon-receipts-meta">{{ t('comment.deleteNotice') }}</p>
        <div class="anon-receipts-actions">
          <FsusButton native-type="button" variant="danger" size="sm" :loading="busy" @click="runMgmtAction('delete')">
            {{ t('comment.anon.confirmDelete') }}
          </FsusButton>
          <FsusButton native-type="button" variant="ghost" size="sm" :disabled="busy" @click="activePanel = 'none'">
            {{ t('comment.keep') }}
          </FsusButton>
        </div>
      </div>

      <details class="anon-key-backup">
        <summary class="anon-key-summary">{{ t('comment.anon.backupKey') }}</summary>
        <div class="anon-key-body">
          <p class="anon-receipts-meta">{{ t('comment.anon.keyBackupHint') }}</p>
          <div class="anon-receipts-actions">
            <FsusButton native-type="button" variant="ghost" size="sm" @click="copyKeyBackup">
              {{ copied ? t('comment.anon.copied') : t('comment.anon.copyKey') }}
            </FsusButton>
          </div>
        </div>
      </details>
    </div>
  </details>
</template>

<style scoped>
.anon-receipts {
  margin-block-start: var(--fsus-space-4);
  padding-block-start: var(--fsus-space-3);
  border-block-start: 1px solid var(--fsus-border);
}

.anon-receipts-summary {
  padding-block: var(--fsus-space-1);
  color: var(--fsus-color-text-quiet);
  font-size: var(--fsus-typography-caption-md-size);
  font-weight: 500;
  cursor: pointer;
}

.anon-receipts-summary:hover {
  color: var(--fsus-ink);
}

.anon-receipts-summary:focus-visible,
.anon-key-summary:focus-visible {
  outline: 2px solid var(--fsus-color-focus-ring);
  outline-offset: 2px;
  border-radius: var(--fsus-radius-control-small);
}

.anon-receipts-body {
  display: grid;
  gap: var(--fsus-space-3);
  margin-block-start: var(--fsus-space-2);
}

.anon-receipts-meta,
.anon-receipts-status {
  margin: 0;
  color: var(--fsus-color-text-quiet);
  font-size: var(--fsus-typography-caption-md-size);
  line-height: 1.5;
}

.anon-receipts-status {
  color: var(--fsus-ink);
}

.anon-receipts-actions {
  display: flex;
  flex-wrap: wrap;
  align-items: center;
  gap: var(--fsus-space-2);
}

.anon-receipts-subform {
  display: grid;
  gap: var(--fsus-space-2);
  padding-block-start: var(--fsus-space-2);
  border-block-start: 1px solid var(--fsus-border);
}

.anon-key-backup {
  padding-block-start: var(--fsus-space-2);
  border-block-start: 1px solid var(--fsus-border);
}

.anon-key-summary {
  color: var(--fsus-color-text-quiet);
  font-size: var(--fsus-typography-caption-md-size);
  cursor: pointer;
}

.anon-key-body {
  display: grid;
  gap: var(--fsus-space-2);
  margin-block-start: var(--fsus-space-2);
}
</style>
