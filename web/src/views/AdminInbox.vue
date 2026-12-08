<script setup lang="ts">
import { siteLocale, t } from '../siteLocale'
import { computed, nextTick, onBeforeUnmount, onMounted, ref, watch, type InputHTMLAttributes } from 'vue'
import { FsusAlert, FsusButton, FsusDialog, FsusInlineActions, FsusInput, FsusSelect, FsusTag } from '@ozwasyd/fsusui'
import { isNoticeRecipient } from '../../contracts/admin-inbox-notice'
import InboxSplitWorkspace from '../components/InboxSplitWorkspace.vue'
import { AdminInboxController, adminInboxStatusTransitions as transitions } from '../admin/adminInboxController'
import { createSnapshotRefs, snapshotFields } from '../authoring/snapshotFields'
import { useDelayedBusy } from '../delayedBusy'
import { createInboxTimeFormatter, inboxBubbleVariant, inboxStatusTagType, type InboxRenderedMessage } from '../inboxPresentation'

const props = defineProps<{ sessionSignal: AbortSignal }>()
const emit = defineEmits<{ sessionLost: [error: unknown] }>()
const statusReasonAttrs = { id: 'admin-inbox-status-reason' } satisfies InputHTMLAttributes
const noticeAccountAttrs = { id: 'admin-notice-account' } satisfies InputHTMLAttributes
const noticeSubjectAttrs = { id: 'admin-notice-subject' } satisfies InputHTMLAttributes

const workspace = ref<InstanceType<typeof InboxSplitWorkspace>>()
const statuses = ['admin.inbox.m6', 'admin.inbox.m7', 'admin.inbox.m8'] as const
const senders = ['nav.security', 'admin.inbox.m31', 'admin.inbox.m32'] as const
const timeFormat = computed(() => createInboxTimeFormatter(siteLocale.value))

let opener: HTMLElement | undefined

const controller = new AdminInboxController({
  hooks: {
    onSessionLost: error => emit('sessionLost', error),
    onReset: () => { opener = undefined },
    onThreadOpened: async () => {
      await nextTick()
      workspace.value?.focusThreadHeading()
    },
    onThreadRefreshed: () => nextTick(),
    onThreadClosed: () => {
      void nextTick(() => {
        if (opener?.isConnected) opener.focus({ preventScroll: true })
      })
    },
    onBeforeApplyLatestThread: conversationId => {
      const focus = document.activeElement
      if (!workspace.value?.containsThreadFocus(focus)) return
      return () => {
        void nextTick(() => {
          if (!props.sessionSignal.aborted && state.thread?.conversation.id === conversationId &&
              focus && !focus.isConnected && document.activeElement === document.body) {
            workspace.value?.focusThreadHeading()
          }
        })
      }
    },
    onBeforeApplyLiveQueuePage: () => {
      const focus = document.activeElement
      if (!workspace.value?.containsListFocus(focus)) return
      return () => {
        void nextTick(() => {
          if (!props.sessionSignal.aborted && focus && !focus.isConnected && document.activeElement === document.body) {
            workspace.value?.focusList()
          }
        })
      }
    },
  },
})

controller.bindSession(props.sessionSignal, { autoLoad: false })
const queueAction = ref<'refresh' | 'more' | null>(null)
const threadAction = ref<'reload' | 'earlier' | null>(null)
const { state, update } = snapshotFields(createSnapshotRefs(controller.snapshot(), ['rows', 'thread']), key => {
  if (key === 'queuePending' && !state.queuePending) queueAction.value = null
  if (key === 'threadPending' && !state.threadPending) threadAction.value = null
})
const queueRefreshLoading = useDelayedBusy(() => state.queuePending && queueAction.value === 'refresh')
const queueMoreLoading = useDelayedBusy(() => state.queuePending && queueAction.value === 'more')
const threadReloadLoading = useDelayedBusy(() => state.threadPending && threadAction.value === 'reload')
const threadEarlierLoading = useDelayedBusy(() => state.threadPending && threadAction.value === 'earlier')

const unsubscribe = controller.subscribe(() => update(controller.snapshot()))

function bind<K extends keyof typeof state>(key: K, write: (value: (typeof state)[K]) => void) {
  return computed({ get: () => state[key], set: write })
}
const filter = bind('filter', value => controller.setFilter(value))
const order = bind('order', value => controller.setOrder(value))
const reply = bind('reply', value => controller.setReply(value))
const destination = bind('destination', value => controller.setDestination(value))
const reason = bind('reason', value => controller.setReason(value))
const composeNotice = bind('composeNotice', value => controller.setComposeNotice(value))
const recipient = bind('recipient', value => controller.setRecipient(value))
const noticeSubject = bind('noticeSubject', value => controller.setNoticeSubject(value))
const noticeBody = bind('noticeBody', value => controller.setNoticeBody(value))
const filterOptions = computed(() => [
  { value: '', label: t('admin.inbox.m5') },
  { value: 'open', label: t('admin.inbox.m6') },
  { value: 'pending', label: t('admin.inbox.m7') },
  { value: 'closed', label: t('admin.inbox.m8') },
  ...(state.sharedRead ? [
    { value: 'unread', label: t('admin.inbox.m9') },
    { value: 'system', label: t('admin.inbox.m10') },
  ] : []),
])
const orderOptions = computed(() => [
  { value: 'created', label: t('admin.inbox.m12') },
  { value: 'activity', label: t('admin.inbox.m13') },
])
const destinationOptions = computed(() => state.thread
  ? transitions[state.thread.conversation.status].map(value => ({ value, label: t(statuses[value]) })) : [])

const renderedMessages = computed<readonly InboxRenderedMessage[]>(() => {
  const current = state.thread
  if (!current) return []
  const formatter = timeFormat.value
  const internalLabel = t('admin.inbox.m49')
  return current.messages.map(message => ({
    id: String(message.id),
    variant: inboxBubbleVariant(message.sender, 'admin', message.internal),
    author: `${t(senders[message.sender])}${message.internal ? ` · ${internalLabel}` : ''}`,
    meta: formatter.full(message.at),
    body: message.body,
  }))
})

const threadKey = computed(() => {
  const current = state.thread
  if (!current) return ''
  const closed = current.conversation.status === 2
  return `${current.conversation.id}-${current.repliesEnabled ? 'r' : 'n'}-${current.version ? 'v' : 'x'}-${closed}`
})

function openThread(id: bigint, before: string | null = null, event?: MouseEvent) {
  if (event?.currentTarget instanceof HTMLElement) opener = event.currentTarget
  threadAction.value = before ? 'earlier' : null
  void controller.openThread(id, before)
}

const loadQueue = (cursor: string | null = null, action: 'refresh' | 'more' | null = cursor ? 'more' : 'refresh') => {
  queueAction.value = action
  void controller.loadQueue(cursor)
}
const clearNotice = () => { if (!state.noticePending) controller.clearNotice() }
const reloadThread = () => { threadAction.value = 'reload'; void controller.reloadThread() }

watch(() => props.sessionSignal, signal => { controller.bindSession(signal, { autoLoad: true }) }, { flush: 'sync' })
onMounted(() => { if (!props.sessionSignal.aborted) loadQueue(null, null) })
onBeforeUnmount(() => { unsubscribe(); controller.dispose() })
</script>

<template>
  <section class="inbox-admin" aria-labelledby="admin-inbox-title">
    <h2 id="admin-inbox-title" class="inbox-admin-sr-title">{{ t('admin.inbox.m1') }}</h2>
    <FsusAlert v-if="state.failed && !composeNotice" :title="t(state.failed)" tone="danger" :closable="false" show-icon />
    <FsusAlert v-if="state.notice" :title="t(state.notice)" tone="success" :closable="false" show-icon />

    <InboxSplitWorkspace ref="workspace"
      :has-selection="Boolean(state.thread)" :has-thread="Boolean(state.thread)" :list-label="t('admin.inbox.m1')" :detail-label="t('admin.inbox.m1')"
      :list-busy="state.queuePending" :list-empty="state.rows.length === 0" :list-error="Boolean(state.failed)" :empty-list-title="t('admin.inbox.m21')"
      :has-more="Boolean(state.next)" :more-loading="queueMoreLoading" :more-label="t('admin.inbox.m24')"
      :thread-key="threadKey" :thread-title="state.thread?.conversation.subject ?? ''" thread-title-tag="h3"
      :thread-busy="state.threadPending || state.replyPending || state.statusPending" show-back :back-disabled="state.replyPending || state.statusPending"
      :back-label="t('admin.inbox.m25')" :has-earlier="Boolean(state.thread?.previous)" :earlier-loading="threadEarlierLoading"
      :earlier-label="t('admin.inbox.m29')" :messages="renderedMessages"
      :reply-enabled="Boolean(state.thread && state.thread.repliesEnabled && state.thread.conversation.status !== 2)"
      reply-input-id="admin-inbox-reply" :reply-label="t('admin.inbox.m33')" v-model:reply-model="reply"
      :reply-disabled="state.replyPending" :reply-pending="state.replyPending" :reply-submit-label="t('admin.inbox.m34')"
      :has-composer-extra="Boolean(state.thread?.version)" :empty-selection-title="t('admin.inbox.m1')"
      @load-more="loadQueue(state.next)" @back="controller.closeThread()"
      @load-earlier="state.thread && state.thread.previous && openThread(state.thread.conversation.id, state.thread.previous)"
      @submit-reply="controller.sendReply()">
      <template #list-toolbar>
        <div class="inbox-admin-filters">
          <FsusSelect v-model="filter" :options="filterOptions" v-bind="{ 'aria-label': t('admin.inbox.m4') }" />
          <FsusSelect v-if="state.activityAvailable" v-model="order" :options="orderOptions" v-bind="{ 'aria-label': t('admin.inbox.m11') }" />
        </div>
        <div class="inbox-admin-toolbar-actions">
          <FsusButton variant="ghost" :loading="queueRefreshLoading" @click="loadQueue()">{{ t('admin.inbox.m14') }}</FsusButton>
          <FsusButton v-if="state.noticesEnabled" variant="primary" :disabled="state.noticePending" @click="composeNotice = true">{{ t('admin.inbox.m15') }}</FsusButton>
        </div>
      </template>

      <template #list-items>
        <div v-for="item in state.rows" :key="String(item.id)" class="inbox-admin-item"
          :class="{ 'is-selected': state.thread?.conversation.id === item.id }" role="listitem">
          <button type="button" class="inbox-admin-subject" @click="openThread(item.id, null, $event)">{{ item.subject }}</button>
          <div class="inbox-admin-item-meta">
            <FsusTag size="sm" :tone="inboxStatusTagType(item.status)">{{ t(statuses[item.status]) }}</FsusTag>
            <small>{{ t(item.system ? 'admin.inbox.m22' : 'admin.inbox.m23') }}</small>
            <small v-if="item.unread" class="inbox-admin-unread">{{ t('admin.inbox.m47', { count: item.unread }) }}</small>
            <small class="inbox-admin-time">{{ timeFormat.compact(item.updated) }}</small>
          </div>
        </div>
      </template>

      <template #thread-actions>
        <FsusButton v-if="state.thread && (state.thread.version || state.thread.liveEnabled || state.needsRefresh)" variant="ghost"
          :loading="threadReloadLoading" @click="reloadThread">{{ t('admin.inbox.m26') }}</FsusButton>
      </template>

      <template v-if="state.thread" #thread-context>
        <FsusTag size="sm" :tone="inboxStatusTagType(state.thread.conversation.status)">{{ t(statuses[state.thread.conversation.status]) }}</FsusTag>
        <span>{{ t(state.thread.conversation.system ? 'admin.inbox.m22' : 'admin.inbox.m23') }}</span>
        <span class="inbox-admin-account">{{ t('admin.inbox.m48', { account: state.thread.conversation.account }) }}</span>
        <FsusTag v-if="state.thread.conversation.unread" size="sm">{{ t('admin.inbox.m47', { count: state.thread.conversation.unread }) }}</FsusTag>
      </template>

      <template v-if="state.unreadAckFailed" #thread-context-extra>
        <div class="inbox-admin-alert-row">
          <FsusAlert :title="t('admin.inbox.m27')" tone="warning" :closable="false" show-icon />
          <FsusButton :loading="state.readPending" @click="controller.retryRead()">{{ t('admin.inbox.m28') }}</FsusButton>
        </div>
      </template>

      <template v-if="state.thread?.version" #composer-extra>
        <form class="inbox-admin-status-form" @submit.prevent="controller.saveStatus()">
          <div class="inbox-admin-field inbox-admin-status-select">
            <span class="inbox-admin-field-label" aria-hidden="true">{{ t('admin.inbox.m35') }}</span>
            <FsusSelect v-model="destination" :options="destinationOptions" :placeholder="t('admin.inbox.m36')" :disabled="state.statusPending" v-bind="{ 'aria-label': t('admin.inbox.m35') }" />
          </div>
          <div class="inbox-admin-field inbox-admin-status-reason">
            <label for="admin-inbox-status-reason">{{ t('admin.inbox.m37') }}</label>
            <FsusInput v-bind="statusReasonAttrs" :model-value="reason" :disabled="state.statusPending" @update:model-value="value => reason = String(value)" />
          </div>
          <div class="inbox-admin-status-actions">
            <FsusButton native-type="submit" :loading="state.statusPending"
              :disabled="state.replyPending || destination === undefined || !reason.trim() || reason.trim().length > 256">{{ t('admin.inbox.m38') }}</FsusButton>
          </div>
        </form>
      </template>
    </InboxSplitWorkspace>

    <FsusDialog v-if="state.noticesEnabled" :open="composeNotice" :title="t('admin.inbox.m15')" :teleported="false"
      width="min(32rem, calc(100vw - 2rem))" :close-on-escape="!state.noticePending" :close-on-click-backdrop="!state.noticePending"
      :show-close="!state.noticePending" @update:open="open => { if (!open) clearNotice() }">
      <form id="admin-inbox-notice-form" class="inbox-admin-notice-form" @submit.prevent="controller.sendNotice()">
        <FsusAlert v-if="state.failed" :title="t(state.failed)" tone="danger" :closable="false" show-icon />
        <div class="inbox-admin-field">
          <label for="admin-notice-account">{{ t('admin.inbox.m16') }}</label>
          <FsusInput v-bind="noticeAccountAttrs" :model-value="recipient" :disabled="state.noticePending" @update:model-value="value => recipient = String(value)" />
        </div>
        <div class="inbox-admin-field">
          <label for="admin-notice-subject">{{ t('admin.inbox.m17') }}</label>
          <FsusInput v-bind="noticeSubjectAttrs" :model-value="noticeSubject" :disabled="state.noticePending" @update:model-value="value => noticeSubject = String(value)" />
        </div>
        <div class="inbox-admin-field">
          <label for="admin-notice-body">{{ t('admin.inbox.m18') }}</label>
          <FsusInput id="admin-notice-body" type="textarea" :rows="3" :model-value="noticeBody" :disabled="state.noticePending"
            @update:model-value="value => noticeBody = String(value)" />
        </div>
      </form>
      <template #footer>
        <FsusInlineActions>
          <FsusButton :disabled="state.noticePending" @click="clearNotice">{{ t('admin.inbox.m20') }}</FsusButton>
          <FsusButton native-type="submit" variant="primary" v-bind="{ form: 'admin-inbox-notice-form' }" :loading="state.noticePending"
            :disabled="!isNoticeRecipient(recipient.trim()) || !noticeBody.trim()">{{ t('admin.inbox.m19') }}</FsusButton>
        </FsusInlineActions>
      </template>
    </FsusDialog>
  </section>
</template>

<style scoped lang="scss">
@use '../admin-collection' as collection;
@use '../shared-fields' as fields;
.inbox-admin { display: grid; gap: var(--fsus-space-3); min-inline-size: 0; }
.inbox-admin-sr-title { @include collection.sr-title; }
.inbox-admin-filters { display: grid; grid-template-columns: minmax(0, 1fr); gap: var(--fsus-space-2); }
.inbox-admin-toolbar-actions, .inbox-admin-status-actions { display: flex; flex-wrap: wrap; gap: var(--fsus-space-2); align-items: safe center; }
.inbox-admin-toolbar-actions { justify-content: space-between; }
.inbox-admin-notice-form { display: grid; gap: var(--fsus-space-4); }
.inbox-admin-status-form { display: grid; gap: var(--fsus-space-3); padding: var(--fsus-space-3) var(--fsus-space-4); border-block-start: 1px solid var(--fsus-color-border-lighter); background: var(--fsus-color-surface-base); }
.inbox-admin-field { @include fields.account-field; }
.inbox-admin-field label, .inbox-admin-field-label { @include fields.account-label; }
.inbox-admin-item { display: grid; gap: var(--fsus-space-1); padding: var(--fsus-space-3); border-inline-start: 2px solid transparent; background: transparent; transition: background-color var(--fsus-motion-control-fast) var(--fsus-motion-standard), border-color var(--fsus-motion-control-fast) var(--fsus-motion-standard); }
.inbox-admin-item + .inbox-admin-item { border-block-start: 1px solid var(--fsus-color-border-lighter); }
.inbox-admin-item:hover { background: var(--fsus-color-fill-light); }
.inbox-admin-item.is-selected { border-inline-start-color: var(--fsus-color-action-primary); background: var(--fsus-state-selected-bg, var(--fsus-color-fill-light)); }
.inbox-admin-subject { display: block; inline-size: 100%; min-block-size: var(--fsus-control-height); padding-block: var(--fsus-space-1); padding-inline: 0; border: 0; background: transparent; color: var(--fsus-color-text-primary); font: inherit; font-size: var(--fsus-typography-body-md-size); font-weight: var(--fsus-typography-weight-medium); line-height: 1.4; text-align: start; cursor: pointer; overflow-wrap: anywhere; }
.inbox-admin-subject:focus-visible { outline: 2px solid var(--fsus-color-action-primary); outline-offset: 2px; border-radius: var(--fsus-radius-control-small); }
.inbox-admin-item-meta { display: flex; flex-wrap: wrap; align-items: safe center; gap: var(--fsus-space-2); color: var(--fsus-color-text-muted); font-size: var(--fsus-typography-caption-sm-size); }
.inbox-admin-unread { color: var(--fsus-color-action-primary); font-weight: var(--fsus-typography-weight-medium); }
.inbox-admin-time { margin-inline-start: auto; font-variant-numeric: tabular-nums; }
.inbox-admin-alert-row { display: grid; gap: var(--fsus-space-2); padding: var(--fsus-space-2) var(--fsus-space-4) var(--fsus-space-3); }
.inbox-admin-account { overflow-wrap: anywhere; }
@container inbox-composer (inline-size >= 28rem) { .inbox-admin-status-form { grid-template-columns: minmax(8rem, 10rem) minmax(0, 1fr) auto; align-items: end; } }
@media (prefers-reduced-motion: reduce) { .inbox-admin-item { transition-duration: 1ms; } }
</style>
