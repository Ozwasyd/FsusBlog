<script setup lang="ts">
import { t, type MessageKey } from '../siteLocale'
import { onBeforeUnmount, ref, shallowRef, watch } from 'vue'
import { FsusAlert, FsusButton, FsusDialog, FsusFormItem, FsusInput, FsusSelect } from '@ozwasyd/fsusui'
import { ApiError } from '../../contracts/client'
import { commentReportReasons, reportComment, type CommentReportReason } from '../../contracts/comment-reports'
import { WireLimits } from '../../contracts/wire-constants.generated'
import { currentSession, identityEpoch } from '../session'

const props = defineProps<{ articleId: number; commentId?: string }>()
const emit = defineEmits<{ close: [] }>()
const reasonLabels: Record<CommentReportReason, MessageKey> = {
  spam: 'comment.reason.spam', harassment: 'comment.reason.harassment', hate: 'comment.reason.hate', privacy: 'comment.reason.privacy',
  illegal: 'comment.reason.illegal', misinformation: 'comment.reason.misinformation', other: 'comment.reason.other',
}
const reason = ref<CommentReportReason | null>(null)
const detail = ref('')
const pending = ref(false)
const error = ref<MessageKey | ''>('')
const receipt = shallowRef<Awaited<ReturnType<typeof reportComment>>>()
let request: AbortController | undefined

function reset() {
  request?.abort()
  request = undefined
  reason.value = null
  detail.value = ''
  pending.value = false
  error.value = ''
  receipt.value = undefined
}

function close() {
  reset()
  emit('close')
}

function dismiss(done: () => void) {
  close()
  done()
}

watch([() => props.articleId, () => props.commentId], reset, { flush: 'sync' })
watch([identityEpoch, () => currentSession.value?.siteSessionId], close, { flush: 'sync' })
onBeforeUnmount(reset)

async function send() {
  const target = props.commentId
  const category = reason.value
  const session = currentSession.value
  if (!target || !category || !session?.siteSessionId || session.expiresAt <= Date.now() || pending.value || receipt.value) return
  const controller = new AbortController()
  const epoch = identityEpoch.value
  request = controller
  pending.value = true
  error.value = ''
  try {
    const result = await reportComment(props.articleId, target, category, detail.value, session.siteSessionId, controller.signal)
    if (!controller.signal.aborted && epoch === identityEpoch.value && session.siteSessionId === currentSession.value?.siteSessionId)
      receipt.value = result
  } catch (failure) {
    if (!controller.signal.aborted && epoch === identityEpoch.value && session.siteSessionId === currentSession.value?.siteSessionId)
      error.value = failure instanceof ApiError && failure.status === 404
        ? 'comment.reportUnavailable' : 'comment.reportUnconfirmed'
  } finally {
    if (request === controller) {
      request = undefined
      pending.value = false
    }
  }
}
</script>

<template>
  <FsusDialog :open="!!commentId" :title="t('comment.reportTitle')" destroy-on-close
    :close-on-click-backdrop="false" :before-close="dismiss" width="min(calc(100vw - 2rem), 30rem)">
    <p v-if="receipt" role="status">
      {{ receipt.duplicate ? t('comment.reportDuplicate') : t('comment.reportSaved') }}
      {{ t('comment.reportId', { id: String(receipt.id) }) }}
    </p>
    <div v-else class="comment-report-fields">
      <FsusSelect :model-value="reason" @update:model-value="value => reason = commentReportReasons.find(choice => choice === value) ?? null" v-bind="{ 'aria-label': t('comment.reportReason') }" :placeholder="t('comment.chooseReason')" :disabled="pending" :options="commentReportReasons.map(value => ({ value, label: t(reasonLabels[value]) }))" />
      <FsusFormItem :label="t('comment.reportDetails')">
        <FsusInput :model-value="detail" @update:model-value="value => detail = String(value)" type="textarea" v-bind="{ rows: 4, maxlength: WireLimits.CommentReportDetailChars }"
          :disabled="pending" />
      </FsusFormItem>
      <FsusAlert v-if="error" :title="t(error)" tone="danger" :closable="false" :show-icon="false" />
    </div>
    <template #footer>
      <FsusButton native-type="button" @click="close">{{ receipt ? t('comment.close') : t('comment.cancel') }}</FsusButton>
      <FsusButton v-if="!receipt" native-type="button" variant="primary" :disabled="!reason || pending" :loading="pending" @click="send">
        {{ t('comment.sendReport') }}
      </FsusButton>
    </template>
  </FsusDialog>
</template>

<style scoped>
.comment-report-fields { display: grid; gap: var(--fsus-space-3); }
</style>
