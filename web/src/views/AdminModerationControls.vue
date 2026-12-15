<script setup lang="ts">
import type { HTMLAttributes, InputHTMLAttributes } from 'vue'
import { computed, nextTick, onMounted, onUnmounted, ref, shallowRef, watch } from 'vue'
import {
  FsusAlert, FsusButton, FsusCheckbox, FsusCopyableDetail, FsusDialog, FsusEmptyState,
  FsusInlineActions, FsusInput, FsusResourceList, FsusResourceListItem,
  FsusSkeleton, FsusTag, FsusTimeline, FsusTimelineItem,
} from '@ozwasyd/fsusui'
import { ApiError } from '../../contracts/aeds'
import { type AdminCommentCursor } from '../../contracts/admin-identity'
import { validModerationReason } from '../../contracts/admin-moderation'
import { validModerationCoordinates } from '../../contracts/comment-moderation-timeline'
import { WireLimits } from '../../contracts/wire-constants.generated'
import {
  AdminModerationController,
  moderationCoordinate as coordinate,
  type ModerationDisplayMessage,
} from '../admin/adminModerationController'
import { useDelayedBusy } from '../delayedBusy'
import { t, type MessageKey } from '../siteLocale'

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

const statuses = ['admin.moderation.m1', 'admin.moderation.m2', 'admin.moderation.m3', 'account.message158'] as const
const eventLabels: Record<string, MessageKey> = {
  create: 'admin.moderation.m5', approve: 'admin.moderation.m2', reject: 'admin.moderation.m3', hide: 'account.message158',
  edit: 'admin.moderation.m6', delete: 'admin.moderation.m7', appeal: 'admin.moderation.m8', appeal_decision: 'admin.moderation.m9',
}
const rejectPresetKeys: readonly MessageKey[] = [
  'admin.moderation.presetSpam',
  'admin.moderation.presetAbuse',
  'admin.moderation.presetOffTopic',
  'admin.moderation.presetPolicy',
]

const controller = new AdminModerationController({
  hooks: {
    onSessionLost: error => emit('sessionLost', error),
  },
})

const state = shallowRef(controller.snapshot())
const unsubscribe = controller.subscribe(() => { state.value = controller.snapshot() })

const rejectTarget = ref<string | null>(null)
const rejectReason = ref('')
const rejectInputId = 'admin-moderation-reject-reason'

const trimmedRejectReason = computed(() => rejectReason.value.trim())
const rejectReasonValid = computed(() => validModerationReason(trimmedRejectReason.value))
const comments = computed(() => state.value.queue?.comments ?? [])
const selectedCount = computed(() => state.value.selected.size)
const batchEnabled = computed(() => state.value.queue?.batchEnabled === true && comments.value.length > 0)
const selectableLimit = computed(() => Math.min(comments.value.length, WireLimits.AdminModerationBatchCount))
const allSelected = computed(() => selectableLimit.value > 0 && selectedCount.value >= selectableLimit.value)
const someSelected = computed(() => selectedCount.value > 0 && selectedCount.value < selectableLimit.value)

const historyArticle = computed({ get: () => state.value.historyArticle, set: value => controller.setHistoryArticle(value) })
const historyComment = computed({ get: () => state.value.historyComment, set: value => controller.setHistoryComment(value) })
const historyDialogOpen = computed({ get: () => state.value.historyDialogOpen, set: open => controller.setHistoryDialogOpen(open) })
const canReadHistory = computed(() => !state.value.historyLoading && validModerationCoordinates(state.value.historyArticle, state.value.historyComment))

watch(() => props.sessionSignal, signal => {
  rejectTarget.value = null
  rejectReason.value = ''
  controller.bindSession(signal, { autoLoad: true })
}, { immediate: true, flush: 'sync' })

watch(selectedCount, count => {
  if (count === 0 && rejectTarget.value === 'batch') {
    rejectTarget.value = null
    rejectReason.value = ''
  }
})

onMounted(() => { if (!props.sessionSignal.aborted && !state.value.queue) void controller.load() })
onUnmounted(() => { unsubscribe(); controller.dispose() })

const refreshRequested = ref(false)
watch(() => state.value.busy, active => { if (!active) refreshRequested.value = false }, { flush: 'sync' })
const refreshLoading = useDelayedBusy(() => state.value.busy && refreshRequested.value)
const load = (after: AdminCommentCursor | null = null) => {
  rejectTarget.value = null
  rejectReason.value = ''
  refreshRequested.value = after === null
  return controller.load(after)
}

function isRowLoading(item: AdminCommentCursor, decision: 1 | 2): boolean {
  return state.value.busy && state.value.activeKey === coordinate(item) && state.value.activeDecision === decision
}

function isBatchLoading(decision: 1 | 2): boolean {
  return state.value.busy && state.value.activeKey === 'batch' && state.value.activeDecision === decision
}

function closeReject(): void {
  if (state.value.busy) return
  rejectTarget.value = null
  rejectReason.value = ''
}

async function openReject(key: string): Promise<void> {
  if (state.value.busy) return
  if (rejectTarget.value === key) {
    closeReject()
    return
  }
  rejectTarget.value = key
  rejectReason.value = ''
  await nextTick()
  document.getElementById(rejectInputId)?.focus()
}

function pickRejectPreset(key: MessageKey): void {
  if (state.value.busy) return
  rejectReason.value = t(key)
}

async function approveOne(item: AdminCommentCursor): Promise<void> {
  if (state.value.busy) return
  rejectTarget.value = null
  rejectReason.value = ''
  await controller.reviewOne(item, 1, t('admin.moderation.defaultApproveReason'))
}

async function confirmRejectOne(item: AdminCommentCursor): Promise<void> {
  if (state.value.busy || !rejectReasonValid.value) return
  const ok = await controller.reviewOne(item, 2, trimmedRejectReason.value)
  if (ok) {
    rejectTarget.value = null
    rejectReason.value = ''
  }
}

async function approveSelected(): Promise<void> {
  if (state.value.busy || selectedCount.value === 0) return
  rejectTarget.value = null
  rejectReason.value = ''
  await controller.reviewSelected(1, t('admin.moderation.defaultApproveReason'))
}

async function confirmRejectSelected(): Promise<void> {
  if (state.value.busy || selectedCount.value === 0 || !rejectReasonValid.value) return
  const ok = await controller.reviewSelected(2, trimmedRejectReason.value)
  if (ok) {
    rejectTarget.value = null
    rejectReason.value = ''
  }
}

function onRejectKeydown(event: KeyboardEvent): void {
  if (event.key === 'Escape') {
    event.preventDefault()
    closeReject()
  }
}

const nativeInputAttrs = {
  reject: { id: rejectInputId, enterkeyhint: 'done' as const, maxlength: 500 },
  historyArticle: { id: 'admin-comment-history-article' },
  historyComment: { id: 'admin-comment-history-comment' },
} satisfies Record<string, InputHTMLAttributes>
</script>

<template>
  <section class="admin-moderation" aria-labelledby="admin-moderation-heading">
    <h2 id="admin-moderation-heading" class="moderation-sr-title">{{ t('admin.moderation.m32') }}</h2>

    <div class="moderation-toolbar">
      <div class="moderation-toolbar-start">
        <FsusCheckbox
          v-if="batchEnabled"
          :model-value="allSelected"
          :indeterminate="someSelected"
          :disabled="state.busy"
          @update:model-value="controller.toggleSelectAll()"
        >
          {{ t('admin.moderation.selectAllPage') }}
        </FsusCheckbox>
        <span v-if="state.queue" class="moderation-count" role="status">
          {{ selectedCount > 0
            ? t('admin.moderation.selectedCount', { count: selectedCount, max: WireLimits.AdminModerationBatchCount })
            : t('admin.moderation.pendingCount', { count: comments.length }) }}
        </span>
        <FsusInlineActions v-if="selectedCount > 0" v-bind="({ 'data-fsus-density': 'compact' }) as HTMLAttributes">
          <FsusButton
            variant="primary"
            size="sm"
            :disabled="state.busy"
            :loading="isBatchLoading(1)"
            @click="approveSelected"
          >
            {{ t('admin.moderation.approveSelected', { count: selectedCount }) }}
          </FsusButton>
          <FsusButton
            variant="ghost"
            tone="danger"
            size="sm"
            :disabled="state.busy"
            @click="openReject('batch')"
          >
            {{ t('admin.moderation.rejectSelected', { count: selectedCount }) }}
          </FsusButton>
          <FsusButton variant="ghost" size="sm" :disabled="state.busy" @click="controller.clearSelection()">
            {{ t('admin.moderation.clearSelection') }}
          </FsusButton>
        </FsusInlineActions>
      </div>
      <FsusButton variant="ghost" size="sm" :disabled="state.busy" :loading="refreshLoading" @click="load()">
        {{ t('account.inboxRefresh') }}
      </FsusButton>
    </div>

    <form v-if="rejectTarget === 'batch' && selectedCount > 0" class="moderation-reject-panel" @submit.prevent="confirmRejectSelected" @keydown="onRejectKeydown">
      <div class="moderation-reject-presets" role="group" :aria-label="t('admin.moderation.quickReasons')">
        <FsusButton
          v-for="preset in rejectPresetKeys"
          :key="preset"
          native-type="button"
          size="sm"
          :variant="trimmedRejectReason === t(preset) ? 'primary' : 'ghost'"
          :disabled="state.busy"
          @click="pickRejectPreset(preset)"
        >
          {{ t(preset) }}
        </FsusButton>
      </div>
      <div class="moderation-reject-row">
        <FsusInput
          v-bind="{ ...nativeInputAttrs.reject, ...({ 'aria-label': t('admin.moderation.m46') }) }"
          :model-value="rejectReason"
          :placeholder="t('admin.moderation.rejectReasonPlaceholder')"
          :disabled="state.busy"
          @update:model-value="value => rejectReason = String(value)"
        />
        <FsusInlineActions v-bind="({ 'data-fsus-density': 'compact' }) as HTMLAttributes">
          <FsusButton
            native-type="submit"
            variant="danger"
            size="sm"
            :disabled="state.busy || !rejectReasonValid"
            :loading="isBatchLoading(2)"
          >
            {{ t('admin.moderation.confirmRejectSelected', { count: selectedCount }) }}
          </FsusButton>
          <FsusButton native-type="button" variant="ghost" size="sm" :disabled="state.busy" @click="closeReject">
            {{ t('comment.cancel') }}
          </FsusButton>
        </FsusInlineActions>
      </div>
      <p v-if="trimmedRejectReason && !rejectReasonValid" class="moderation-validation">{{ t('admin.moderation.m47') }}</p>
    </form>

    <FsusAlert v-if="state.failure" :title="displayMessage(state.failure)" tone="danger" :closable="false" show-icon />
    <FsusAlert v-if="state.notice" :title="displayMessage(state.notice)" tone="success" :closable="false" show-icon />
    <FsusSkeleton v-if="state.busy && !state.queue" animated />

    <template v-if="state.queue">
      <FsusEmptyState v-if="comments.length === 0" :title="t('admin.moderation.m52')" role="status" />
      <FsusResourceList v-else class="moderation-comments" v-bind="({ 'data-fsus-density': 'compact' }) as HTMLAttributes">
        <div v-for="item in comments" :key="`${item.articleId}-${item.commentId}`" class="moderation-comment-row" role="listitem">
          <article class="moderation-comment-card">
            <header class="moderation-comment-header">
              <div class="moderation-comment-head-main">
                <FsusCheckbox
                  v-if="batchEnabled"
                  class="moderation-row-check"
                  :model-value="state.selected.has(coordinate(item))"
                  :disabled="state.busy || (selectedCount >= WireLimits.AdminModerationBatchCount && !state.selected.has(coordinate(item)))"
                  v-bind="({ 'aria-label': t('admin.moderation.m72', { comment: item.commentId.toString() }) }) as HTMLAttributes"
                  @update:model-value="controller.select(item, $event === true)"
                />
                <h3>{{ item.displayName }}</h3>
              </div>
              <p class="moderation-comment-meta">
                {{ t('admin.appeals.m13', { article: item.articleId, comment: item.commentId.toString() }) }}
                · <time :datetime="new Date(item.createdAt).toISOString()">{{ new Date(item.createdAt).toLocaleString() }}</time>
              </p>
            </header>

            <p class="moderation-body">{{ item.body }}</p>

            <div class="moderation-comment-actions">
              <FsusInlineActions v-bind="({ 'data-fsus-density': 'compact' }) as HTMLAttributes">
                <FsusButton
                  variant="primary"
                  size="sm"
                  :disabled="state.busy"
                  :loading="isRowLoading(item, 1)"
                  @click="approveOne(item)"
                >
                  {{ t('admin.moderation.approveAction') }}
                </FsusButton>
                <FsusButton
                  variant="ghost"
                  tone="danger"
                  size="sm"
                  :disabled="state.busy"
                  @click="openReject(coordinate(item))"
                >
                  {{ t('admin.moderation.rejectAction') }}
                </FsusButton>
                <FsusButton variant="ghost" size="sm" :disabled="state.busy" @click="controller.openCommentHistory(item)">
                  {{ t('admin.moderation.inspectHistory') }}
                </FsusButton>
              </FsusInlineActions>
            </div>

            <form v-if="rejectTarget === coordinate(item)" class="moderation-reject-panel" @submit.prevent="confirmRejectOne(item)" @keydown="onRejectKeydown">
              <div class="moderation-reject-presets" role="group" :aria-label="t('admin.moderation.quickReasons')">
                <FsusButton
                  v-for="preset in rejectPresetKeys"
                  :key="preset"
                  native-type="button"
                  size="sm"
                  :variant="trimmedRejectReason === t(preset) ? 'primary' : 'ghost'"
                  :disabled="state.busy"
                  @click="pickRejectPreset(preset)"
                >
                  {{ t(preset) }}
                </FsusButton>
              </div>
              <div class="moderation-reject-row">
                <FsusInput
                  v-bind="{ ...nativeInputAttrs.reject, ...({ 'aria-label': t('admin.moderation.m55') }) }"
                  :model-value="rejectReason"
                  :placeholder="t('admin.moderation.rejectReasonPlaceholder')"
                  :disabled="state.busy"
                  @update:model-value="value => rejectReason = String(value)"
                />
                <FsusInlineActions v-bind="({ 'data-fsus-density': 'compact' }) as HTMLAttributes">
                  <FsusButton
                    native-type="submit"
                    variant="danger"
                    size="sm"
                    :disabled="state.busy || !rejectReasonValid"
                    :loading="isRowLoading(item, 2)"
                  >
                    {{ t('admin.moderation.confirmReject') }}
                  </FsusButton>
                  <FsusButton native-type="button" variant="ghost" size="sm" :disabled="state.busy" @click="closeReject">
                    {{ t('comment.cancel') }}
                  </FsusButton>
                </FsusInlineActions>
              </div>
              <p v-if="trimmedRejectReason && !rejectReasonValid" class="moderation-validation">{{ t('admin.moderation.m47') }}</p>
            </form>
          </article>
        </div>
      </FsusResourceList>

      <div v-if="state.queue.next" class="moderation-more">
        <FsusButton variant="ghost" :disabled="state.busy" @click="load(state.queue.next)">{{ t('admin.taxonomy.m32') }}</FsusButton>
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
@include layout.review-panel('.admin-moderation', '.moderation-sr-title', '.moderation-toolbar', '.moderation-comments');

.moderation-toolbar {
  display: flex;
  flex-wrap: wrap;
  align-items: center;
  justify-content: space-between;
  gap: var(--fsus-space-3);
}

.moderation-toolbar-start {
  display: flex;
  flex-wrap: wrap;
  align-items: center;
  gap: var(--fsus-space-3);
}

.moderation-count {
  color: var(--fsus-color-text-quiet);
  font-size: var(--fsus-typography-caption-md-size);
}

.moderation-comment-row {
  padding: var(--fsus-space-4);
}

.moderation-comment-row + .moderation-comment-row {
  border-block-start: 1px solid var(--fsus-color-border-lighter);
}

.moderation-comment-card {
  display: grid;
  gap: var(--fsus-space-3);
}

.moderation-comment-header {
  display: flex;
  flex-wrap: wrap;
  align-items: baseline;
  justify-content: space-between;
  gap: var(--fsus-space-1) var(--fsus-space-3);
}

.moderation-comment-head-main {
  display: inline-flex;
  align-items: center;
  gap: var(--fsus-space-2);
  min-inline-size: 0;
}

.moderation-comment-head-main h3 {
  @include layout.review-item-heading;
}

.moderation-row-check {
  margin-inline: 0;
}

.moderation-comment-actions {
  display: flex;
  flex-wrap: wrap;
  align-items: center;
  gap: var(--fsus-space-2);
}

.moderation-reject-panel {
  display: grid;
  gap: var(--fsus-space-2);
  padding: var(--fsus-space-3);
  border: 1px solid var(--fsus-color-border-lighter);
  border-radius: var(--fsus-radius-control);
  background: var(--fsus-color-surface-raised);
}

.moderation-reject-presets {
  display: flex;
  flex-wrap: wrap;
  gap: var(--fsus-space-2);
}

.moderation-reject-row {
  display: grid;
  grid-template-columns: minmax(0, 1fr) auto;
  align-items: center;
  gap: var(--fsus-space-2);
}

.moderation-lookup-details {
  border: 1px solid var(--fsus-color-border-lighter);
  border-radius: var(--fsus-radius-panel);
  padding: var(--fsus-space-3) var(--fsus-space-4);
  background: var(--fsus-color-surface-base);
}

.moderation-lookup-details summary {
  cursor: pointer;
  font-size: var(--fsus-typography-caption-md-size);
  font-weight: var(--fsus-typography-weight-medium);
  color: var(--fsus-color-text-quiet);
}

.moderation-lookup-details summary:focus-visible {
  outline: 2px solid var(--fsus-color-action-primary);
  outline-offset: 2px;
  border-radius: var(--fsus-radius-control-small);
}

.moderation-lookup-form {
  margin-block-start: var(--fsus-space-3);
}

.moderation-lookup-form,
.moderation-timeline-event,
.moderation-history-dialog {
  display: grid;
  gap: var(--fsus-space-3);
}

.moderation-lookup-fields {
  display: grid;
  grid-template-columns: repeat(auto-fit, minmax(180px, 1fr));
  gap: var(--fsus-space-3);
}

.moderation-field {
  display: grid;
  gap: var(--fsus-space-1);
}

.moderation-field label {
  @include fields.admin-label;
}

.moderation-status,
.moderation-validation,
.moderation-subheading,
.moderation-body,
.moderation-comment-meta {
  margin: 0;
}

.moderation-status,
.moderation-comment-meta {
  font-size: var(--fsus-typography-caption-md-size);
  color: var(--fsus-color-text-quiet);
}

.moderation-validation {
  font-size: var(--fsus-typography-caption-md-size);
  color: var(--fsus-status-danger);
}

.moderation-subheading {
  @include surface.group-title;
}

.moderation-timeline {
  padding-inline-start: var(--fsus-space-1);
  overflow-wrap: anywhere;
}

.moderation-timeline-head {
  font-size: var(--fsus-typography-caption-md-size);
  color: var(--fsus-color-text-quiet);
}

.moderation-timeline-head strong {
  color: var(--fsus-color-text-primary);
  font-weight: var(--fsus-typography-weight-medium);
}

.moderation-body {
  white-space: pre-wrap;
  overflow-wrap: anywhere;
  font-size: var(--fsus-typography-body-md-size);
  line-height: 1.5;
  color: var(--fsus-color-text-primary);
}

.moderation-revision-meta {
  display: flex;
  flex-wrap: wrap;
  align-items: center;
  gap: var(--fsus-space-2);
  font-size: var(--fsus-typography-caption-md-size);
  color: var(--fsus-color-text-quiet);
}

.moderation-digest-details {
  display: grid;
  gap: var(--fsus-space-2);
}

.moderation-digest-details summary {
  cursor: pointer;
  font-size: var(--fsus-typography-caption-md-size);
  color: var(--fsus-color-text-quiet);
}

.moderation-more {
  display: flex;
  justify-content: flex-start;
}

@media (max-width: 40rem) {
  .moderation-reject-row {
    grid-template-columns: minmax(0, 1fr);
  }
}
</style>
