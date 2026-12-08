<script setup lang="ts">
import type { InputHTMLAttributes } from 'vue'
import type { HTMLAttributes } from 'vue'
import { t, type MessageKey } from '../siteLocale'
import { computed, nextTick, onMounted, onUnmounted, ref, shallowRef, watch } from 'vue'
import {
  FsusInput, FsusAlert, FsusButton, FsusCheckbox, FsusCopyableDetail, FsusDialog, FsusEmptyState,
  FsusInlineActions, FsusResourceList, FsusResourceListItem,
  FsusSkeleton, FsusTag, FsusTimeline, FsusTimelineItem,
} from '@ozwasyd/fsusui'
import { ApiError } from '../../contracts/aeds'
import { type AdminCommentCursor } from '../../contracts/admin-identity'
import { validModerationReason } from '../../contracts/admin-moderation'
import { validModerationCoordinates } from '../../contracts/comment-moderation-timeline'
import { WireLimits } from '../../contracts/wire.generated'
import {
  AdminModerationController,
  moderationCoordinate as coordinate,
  type ModerationDisplayMessage,
} from '../admin/adminModerationController'
import { useDelayedBusy } from '../delayedBusy'

function displayMessage(message: ModerationDisplayMessage): string {
  if (typeof message === 'string') return t(message)
  if ('conflicts' in message) return t(message.key, {
    unavailable: message.conflicts.map(row => t('admin.moderation.m62', {
      article: row.articleId, comment: row.commentId.toString(),
    })).join(' · '),
  })
  return t(message.key, message.params)
}

const props = defineProps<{ sessionSignal: AbortSignal }>()
const emit = defineEmits<{ sessionLost: [error: ApiError] }>()
const batchHeading = ref<HTMLElement>()
const statuses = ['admin.moderation.m1', 'admin.moderation.m2', 'admin.moderation.m3', 'account.message158'] as const
const eventLabels: Record<string, MessageKey> = {
  create: 'admin.moderation.m5', approve: 'admin.moderation.m2', reject: 'admin.moderation.m3', hide: 'account.message158', edit: 'admin.moderation.m6', delete: 'admin.moderation.m7',
  appeal: 'admin.moderation.m8', appeal_decision: 'admin.moderation.m9',
}

const controller = new AdminModerationController({
  hooks: {
    onSessionLost: error => emit('sessionLost', error),
    onBatchClaimed: async isActive => {
      await nextTick()
      if (isActive()) batchHeading.value?.focus()
    },
  },
})

const state = shallowRef(controller.snapshot())
const unsubscribe = controller.subscribe(() => { state.value = controller.snapshot() })

const reason = computed({ get: () => state.value.reason, set: value => controller.setReason(value) })
const trimmedReason = computed(() => state.value.reason.trim())
const reasonValid = computed(() => validModerationReason(trimmedReason.value))
const batchReason = computed({ get: () => state.value.batchReason, set: value => controller.setBatchReason(value) })
const trimmedBatchReason = computed(() => state.value.batchReason.trim())
const batchReasonValid = computed(() => validModerationReason(trimmedBatchReason.value))
const batchExpiry = computed(() => state.value.batchClaims?.length ? Math.min(...state.value.batchClaims.map(row => Number(row.expiresAt))) : null)
const selectedTargets = computed(() => state.value.queue?.comments.filter(row => state.value.selected.has(coordinate(row))) ?? [])
const visibleComments = computed(() => state.value.batchClaims ? selectedTargets.value : state.value.queue?.comments ?? [])
const batchAvailable = computed(() => state.value.queue?.batchEnabled === true &&
  state.value.queue.comments.length>= WireLimits.AdminModerationBatchMinimum && !state.value.claim)
const historyArticle = computed({ get: () => state.value.historyArticle, set: value => controller.setHistoryArticle(value) })
const historyComment = computed({ get: () => state.value.historyComment, set: value => controller.setHistoryComment(value) })
const historyDialogOpen = computed({ get: () => state.value.historyDialogOpen, set: open => controller.setHistoryDialogOpen(open) })
const canReadHistory = computed(() => !state.value.historyLoading && validModerationCoordinates(state.value.historyArticle, state.value.historyComment))

watch(() => props.sessionSignal, signal => { controller.bindSession(signal, { autoLoad: true }) }, { immediate: true, flush: 'sync' })
onMounted(() => { if (!props.sessionSignal.aborted && !state.value.queue) void controller.load() })
onUnmounted(() => { unsubscribe(); controller.dispose() })

const refreshRequested = ref(false)
watch(() => state.value.busy, active => { if (!active) refreshRequested.value = false }, { flush: 'sync' })
const refreshLoading = useDelayedBusy(() => state.value.busy && refreshRequested.value)
const load = (after: AdminCommentCursor | null = null) => { refreshRequested.value = after === null; return controller.load(after) }
const nativeInputAttrs = {
  batchReason: { id: 'admin-moderation-batch-reason' },
  reason: { id: 'admin-moderation-reason' },
  historyArticle: { id: 'admin-comment-history-article' },
  historyComment: { id: 'admin-comment-history-comment' },
} satisfies Record<string, InputHTMLAttributes>

</script>

<template>
  <section class="admin-moderation" aria-labelledby="admin-moderation-heading">
    <h2 id="admin-moderation-heading" class="moderation-sr-title">{{ t('admin.moderation.m32') }}</h2>
    <div class="moderation-panel-actions">
      <FsusButton variant="ghost" :disabled="Boolean(state.claim || state.batchClaims)" :loading="refreshLoading" @click="load()">{{ t('account.inboxRefresh') }}</FsusButton>
    </div>

    <FsusAlert v-if="state.failure" :title="displayMessage(state.failure)" tone="danger" :closable="false" show-icon />
    <FsusAlert v-if="state.notice" :title="displayMessage(state.notice)" tone="success" :closable="false" show-icon />
    <FsusSkeleton v-if="state.busy && !state.queue" animated />

    <template v-if="state.queue">
      <div v-if="batchAvailable" class="moderation-batch-panel">
        <template v-if="state.batchClaims && batchExpiry">
          <h3 ref="batchHeading" tabindex="-1">{{ t('admin.moderation.m44') }}</h3>
          <p role="status">{{ t('admin.moderation.m69', { count: state.batchClaims.length }) }}</p>
          <p class="moderation-expiry">
            {{ t('admin.moderation.m45') }}
            <time :datetime="new Date(batchExpiry).toISOString()">{{ new Date(batchExpiry).toLocaleTimeString() }}</time>
          </p>
          <div class="moderation-field">
            <label for="admin-moderation-batch-reason">{{ t('admin.moderation.m46') }}</label>
            <FsusInput v-bind="nativeInputAttrs.batchReason" type="textarea" :model-value="batchReason" @update:model-value="value => batchReason = String(value)" :disabled="state.busy" />
          </div>
          <p v-if="trimmedBatchReason && !batchReasonValid" class="moderation-validation">{{ t('admin.moderation.m47') }}</p>
          <FsusInlineActions>
            <FsusButton variant="primary" :disabled="state.busy || !batchReasonValid" @click="controller.decideBatch(1)">{{ t('admin.moderation.m48') }}</FsusButton>
            <FsusButton :disabled="state.busy || !batchReasonValid" @click="controller.decideBatch(2)">{{ t('admin.moderation.m49') }}</FsusButton>
            <FsusButton :disabled="state.busy" @click="controller.cancelBatch()">{{ t('admin.moderation.m50') }}</FsusButton>
          </FsusInlineActions>
        </template>
        <div v-else class="moderation-batch-bar">
          <FsusButton :disabled="state.busy || state.selected.size < WireLimits.AdminModerationBatchMinimum" @click="controller.startBatch()">{{ t('admin.moderation.m51') }}</FsusButton>
          <p class="moderation-status" role="status">
            {{ t('admin.moderation.m70', { count: state.selected.size, min: WireLimits.AdminModerationBatchMinimum, max: WireLimits.AdminModerationBatchCount }) }}
          </p>
        </div>
      </div>

      <FsusEmptyState v-if="state.queue.comments.length === 0" :title="t('admin.moderation.m52')" role="status" />
      <FsusResourceList v-else class="moderation-comments" v-bind="({ 'data-fsus-density': 'compact' }) as HTMLAttributes">
        <div v-for="item in visibleComments" :key="`${item.articleId}-${item.commentId}`" class="moderation-comment-row" role="listitem">
          <article class="moderation-comment-card">
            <header class="moderation-comment-header">
              <h3>{{ item.displayName }}</h3>
              <p class="moderation-comment-meta">
                {{ t('admin.appeals.m13', { article: item.articleId, comment: item.commentId.toString() }) }}
                · <time :datetime="new Date(item.createdAt).toISOString()">{{ new Date(item.createdAt).toLocaleString() }}</time>
              </p>
            </header>
            <p class="moderation-body">{{ item.body }}</p>
            <div class="moderation-comment-controls">
              <FsusCheckbox v-if="batchAvailable" class="moderation-selection" :model-value="state.selected.has(coordinate(item))"
                :disabled="state.busy || Boolean(state.batchClaims) || (state.selected.size>= WireLimits.AdminModerationBatchCount && !state.selected.has(coordinate(item)))"
                @update:model-value="controller.select(item, $event === true)">
                {{ t('admin.moderation.m72', { comment: item.commentId.toString() }) }}
              </FsusCheckbox>
              <div v-if="state.claim && controller.isClaimed(item)" class="moderation-claim">
                <p class="moderation-status" role="status">{{ t('admin.moderation.m53') }}</p>
                <p class="moderation-expiry">
                  {{ t('admin.moderation.m54') }}
                  <time :datetime="new Date(Number(state.claim.expiresAt)).toISOString()">{{ new Date(Number(state.claim.expiresAt)).toLocaleTimeString() }}</time>
                </p>
                <div class="moderation-field">
                  <label for="admin-moderation-reason">{{ t('admin.moderation.m55') }}</label>
                  <FsusInput v-bind="nativeInputAttrs.reason" type="textarea" :model-value="reason" @update:model-value="value => reason = String(value)" :disabled="state.busy" />
                </div>
                <p v-if="trimmedReason && !reasonValid" class="moderation-validation">{{ t('admin.moderation.m47') }}</p>
                <FsusInlineActions>
                  <FsusButton variant="primary" :disabled="state.busy || !reasonValid" @click="controller.decide(1)">{{ t('admin.moderation.m56') }}</FsusButton>
                  <FsusButton :disabled="state.busy || !reasonValid" @click="controller.decide(2)">{{ t('admin.moderation.m57') }}</FsusButton>
                  <FsusButton :disabled="state.busy" @click="controller.renew()">{{ t('admin.moderation.m58') }}</FsusButton>
                  <FsusButton :disabled="state.busy" @click="controller.release()">{{ t('admin.moderation.m59') }}</FsusButton>
                </FsusInlineActions>
              </div>
              <FsusInlineActions v-else-if="!state.batchClaims">
                <FsusButton :disabled="state.busy || Boolean(state.claim) || state.selected.size> 0" @click="controller.claimForReview(item)">{{ t('admin.moderation.m60') }}</FsusButton>
                <FsusButton variant="ghost" :disabled="state.busy" @click="controller.openCommentHistory(item)">{{ t('admin.moderation.inspectHistory') }}</FsusButton>
              </FsusInlineActions>
            </div>
          </article>
        </div>
      </FsusResourceList>

      <div v-if="state.queue.next" class="moderation-more">
        <FsusButton variant="ghost" :disabled="state.busy || Boolean(state.claim || state.batchClaims)" @click="load(state.queue.next)">{{ t('admin.taxonomy.m32') }}</FsusButton>
      </div>
    </template>

    <details class="moderation-lookup-details">
      <summary>{{ t('admin.moderation.lookupById') }}</summary>
      <form id="admin-comment-history-form" class="moderation-lookup-form" @submit.prevent="controller.loadHistory()">
        <div class="moderation-lookup-fields">
          <div class="moderation-field">
            <label for="admin-comment-history-article">{{ t('admin.moderation.m35') }}</label>
            <FsusInput :model-value="historyArticle" @update:model-value="value => historyArticle = String(value)" v-bind="{ ...nativeInputAttrs.historyArticle, ...({ inputmode: 'numeric', maxlength: 10 }) }" :disabled="state.busy" />
          </div>
          <div class="moderation-field">
            <label for="admin-comment-history-comment">{{ t('admin.moderation.m36') }}</label>
            <FsusInput :model-value="historyComment" @update:model-value="value => historyComment = String(value)" v-bind="{ ...nativeInputAttrs.historyComment, ...({ inputmode: 'numeric', maxlength: 19 }) }" :disabled="state.busy" />
          </div>
        </div>
        <FsusInlineActions>
          <FsusButton native-type="submit" :disabled="!canReadHistory">{{ t('admin.moderation.m37') }}</FsusButton>
          <FsusButton :disabled="!canReadHistory" @click="controller.loadRevisions()">{{ t('admin.moderation.m38') }}</FsusButton>
        </FsusInlineActions>
      </form>
    </details>

    <FsusDialog :open="historyDialogOpen" :title="t('admin.moderation.historyTitle', { article: historyArticle, comment: historyComment })"
      width="min(36rem, 92vw)" @update:open="visible => { if (!visible) historyDialogOpen = false }">
      <div class="moderation-history-dialog">
        <FsusSkeleton v-if="state.historyLoading" animated />
        <FsusAlert v-else-if="state.historyError" :title="t(state.historyError)" tone="danger" :closable="false" />
        <template v-else>
          <template v-if="state.history">
            <p class="moderation-status" role="status">
              {{ t('admin.moderation.m67', { status: t(state.history.deleted ? 'admin.moderation.m7' : statuses[state.history.currentStatus]) }) }}
            </p>
            <FsusAlert v-if="!state.history.consistent" :title="t('admin.moderation.m39')" tone="warning" :closable="false" />
            <FsusEmptyState v-if="state.history.events.length === 0" :title="t('admin.moderation.m40')" />
            <FsusTimeline v-else class="moderation-timeline">
              <FsusTimelineItem v-for="(event, index) in state.history.events" :key="index" :timestamp="new Date(event.occurredAtUtc).toLocaleString()">
                <div class="moderation-timeline-event">
                  <div class="moderation-timeline-head">
                    <strong>{{ Object.hasOwn(eventLabels, event.eventType) ? t(eventLabels[event.eventType]) : event.eventType }}</strong>
                    <template v-if="eventLabels[event.eventType] !== statuses[event.nextStatus]"> · {{ t(statuses[event.nextStatus]) }}</template>
                    · {{ event.actorType }}
                    · <time :datetime="event.occurredAtUtc">{{ new Date(event.occurredAtUtc).toLocaleString() }}</time>
                  </div>
                  <p v-if="event.reasonCode" class="moderation-body">{{ event.reasonCode }}</p>
                </div>
              </FsusTimelineItem>
            </FsusTimeline>
          </template>

          <template v-if="state.revisions">
            <h4 class="moderation-subheading">{{ t('admin.moderation.m41') }}</h4>
            <FsusResourceList class="moderation-revisions" v-bind="({ 'data-fsus-density': 'compact' }) as HTMLAttributes">
              <FsusResourceListItem v-for="revision in state.revisions.rows" :key="revision.version" :title="t('admin.moderation.m68', { version: revision.version })">
                <div class="moderation-revision-meta">
                  <FsusTag size="sm" tone="info">{{ revision.operation }}</FsusTag>
                  <time :datetime="revision.createdAtUtc">{{ new Date(revision.createdAtUtc).toLocaleString() }}</time>
                </div>
                <p class="moderation-body">{{ revision.content }}</p>
                <details class="moderation-digest-details">
                  <summary>{{ t('admin.moderation.m42') }}</summary>
                  <FsusCopyableDetail :value="revision.contentSha384" />
                </details>
              </FsusResourceListItem>
            </FsusResourceList>
            <FsusInlineActions v-if="state.revisions.next">
              <FsusButton :disabled="!canReadHistory" @click="controller.loadRevisions(state.revisions.next)">{{ t('admin.moderation.m43') }}</FsusButton>
            </FsusInlineActions>
          </template>
        </template>
      </div>
      <template #footer>
        <FsusInlineActions><FsusButton @click="historyDialogOpen = false">{{ t('comment.close') }}</FsusButton></FsusInlineActions>
      </template>
    </FsusDialog>
  </section>
</template>

<style scoped lang="scss">
@use '../admin-surface' as surface;
@use '../review-panel' as layout;
@use '../shared-fields' as fields;
@include layout.review-panel('.admin-moderation', '.moderation-sr-title', '.moderation-panel-actions', '.moderation-comments');
.moderation-lookup-details { border: 1px solid var(--fsus-color-border-lighter); border-radius: var(--fsus-radius-panel); padding: var(--fsus-space-3) var(--fsus-space-4); background: var(--fsus-color-surface-base); }
.moderation-lookup-details summary { cursor: pointer; font-size: var(--fsus-typography-caption-md-size); font-weight: var(--fsus-typography-weight-medium); color: var(--fsus-color-text-quiet); }
.moderation-lookup-details summary:focus-visible { outline: 2px solid var(--fsus-color-action-primary); outline-offset: 2px; border-radius: var(--fsus-radius-control-small); }
.moderation-lookup-form { margin-block-start: var(--fsus-space-3); }
.moderation-lookup-form, .moderation-claim, .moderation-timeline-event, .moderation-history-dialog { display: grid; gap: var(--fsus-space-3); }
.moderation-lookup-fields { display: grid; grid-template-columns: repeat(auto-fit, minmax(180px, 1fr)); gap: var(--fsus-space-3); }
.moderation-field { display: grid; gap: var(--fsus-space-1); }
.moderation-field label { @include fields.admin-label; }
.moderation-status, .moderation-expiry, .moderation-validation, .moderation-subheading, .moderation-body, .moderation-comment-meta { margin: 0; }
.moderation-status, .moderation-expiry, .moderation-comment-meta { font-size: var(--fsus-typography-caption-md-size); color: var(--fsus-color-text-quiet); }
.moderation-validation { font-size: var(--fsus-typography-caption-md-size); color: var(--fsus-status-danger); }
.moderation-subheading { @include surface.group-title; }
.moderation-timeline { padding-inline-start: var(--fsus-space-1); overflow-wrap: anywhere; }
.moderation-timeline-head { font-size: var(--fsus-typography-caption-md-size); color: var(--fsus-color-text-quiet); }
.moderation-timeline-head strong { color: var(--fsus-color-text-primary); font-weight: var(--fsus-typography-weight-medium); }
.moderation-body { white-space: pre-wrap; overflow-wrap: anywhere; font-size: var(--fsus-typography-body-md-size); line-height: 1.5; color: var(--fsus-color-text-primary); }
.moderation-revision-meta { display: flex; flex-wrap: wrap; align-items: center; gap: var(--fsus-space-2); font-size: var(--fsus-typography-caption-md-size); color: var(--fsus-color-text-quiet); }
.moderation-digest-details { display: grid; gap: var(--fsus-space-2); }
.moderation-digest-details summary { cursor: pointer; font-size: var(--fsus-typography-caption-md-size); color: var(--fsus-color-text-quiet); }
.moderation-batch-panel { @include surface.data-region; background: var(--fsus-color-surface-raised); }
.moderation-batch-panel h3, .moderation-batch-panel p { margin: 0; }
.moderation-batch-bar { display: flex; flex-wrap: wrap; align-items: center; gap: var(--fsus-space-3); }
.moderation-comment-row { padding: var(--fsus-space-4); }
.moderation-comment-row + .moderation-comment-row { border-block-start: 1px solid var(--fsus-color-border-lighter); }
.moderation-comment-card { display: grid; gap: var(--fsus-space-3); }
.moderation-comment-header { display: grid; gap: var(--fsus-space-1); }
.moderation-comment-header h3 { @include layout.review-item-heading; }
.moderation-comment-controls { display: flex; flex-wrap: wrap; align-items: center; gap: var(--fsus-space-3); }
.moderation-selection { max-inline-size: 100%; block-size: auto; min-block-size: var(--fsus-control-height); margin-inline: 0; white-space: normal; overflow-wrap: anywhere; }
.moderation-claim { inline-size: 100%; padding: var(--fsus-space-3); border: 1px solid var(--fsus-color-border-lighter); border-radius: var(--fsus-radius-control); background: var(--fsus-color-surface-raised); }
.moderation-more { display: flex; justify-content: flex-start; }
</style>
