<script setup lang="ts">
import { computed, ref, useId, type ComponentPublicInstance, type HTMLAttributes } from 'vue'
import {
  FsusButton, FsusConversationContextBar, FsusConversationList, FsusEmptySelectionState, FsusInboxEmptyState,
  FsusInboxLayout, FsusInput, FsusMessageBubble, FsusMessageTimeline, FsusReplyComposerShell, FsusSkeleton, FsusThreadPanel,
} from '@ozwasyd/fsusui'
import { focusInboxHeading, resolveElementRoot, type InboxRenderedMessage } from '../inboxPresentation'

const props = withDefaults(defineProps<{
  hasSelection: boolean; hasThread: boolean; listLabel: string; detailLabel: string
  listBusy?: boolean; listEmpty?: boolean; listError?: boolean; emptyListTitle: string; emptyListDescription?: string
  hasMore?: boolean; moreLoading?: boolean; moreLabel?: string; threadKey?: string; threadTitle?: string
  threadTitleTag?: 'h2' | 'h3'; threadBusy?: boolean; showBack?: boolean; backDisabled?: boolean; backLabel?: string
  hasEarlier?: boolean; earlierLoading?: boolean; earlierLabel?: string; messages: readonly InboxRenderedMessage[]
  replyEnabled?: boolean; replyInputId?: string; replyLabel?: string; replyPlaceholder?: string; replyModel?: string
  replyDisabled?: boolean; replyPending?: boolean; replySubmitLabel?: string; closedNote?: string
  hasComposerExtra?: boolean; hasEmptyListActions?: boolean; emptySelectionTitle: string; emptySelectionDescription?: string
  detailLoadingTitle?: string; showDetailLoadingBack?: boolean
}>(), {
  listBusy: false, listEmpty: false, listError: false, emptyListDescription: '', hasMore: false, moreLoading: false,
  moreLabel: '', threadKey: '', threadTitle: '', threadTitleTag: 'h2', threadBusy: false, showBack: false,
  backDisabled: false, backLabel: '', hasEarlier: false, earlierLoading: false, earlierLabel: '',
  replyEnabled: false, replyInputId: 'inbox-reply-body', replyLabel: '', replyPlaceholder: '', replyModel: '',
  replyDisabled: false, replyPending: false, replySubmitLabel: '', closedNote: '', hasComposerExtra: false,
  hasEmptyListActions: false, emptySelectionDescription: '', detailLoadingTitle: '', showDetailLoadingBack: false,
})

const emit = defineEmits<{
  'load-more': []; back: []; 'load-earlier': []; 'update:replyModel': [value: string]; 'submit-reply': []
}>()

const listRoot = ref<HTMLElement>()
const threadPanelRef = ref<ComponentPublicInstance | HTMLElement>()
const threadHeadingId = useId()
const showComposerSlot = computed(() => props.replyEnabled || Boolean(props.closedNote) || props.hasComposerExtra)

defineExpose({
  focusList: () => { listRoot.value?.focus({ preventScroll: true }) },
  focusThreadHeading: () => focusInboxHeading(threadPanelRef.value),
  containsListFocus: (node: Element | null) => Boolean(node && listRoot.value?.contains(node)),
  containsThreadFocus: (node: Element | null) => Boolean(node && resolveElementRoot(threadPanelRef.value)?.contains(node)),
})
</script>

<template>
  <FsusInboxLayout class="inbox-ws-shell" v-bind="{ 'data-selected': hasSelection }">
    <div ref="listRoot" class="inbox-ws-list-pane" role="region" :aria-label="listLabel" tabindex="-1" :aria-busy="listBusy">
      <div v-if="$slots['list-toolbar']" class="inbox-ws-toolbar"><slot name="list-toolbar" /></div>
      <slot name="list-before" />
      <FsusSkeleton v-if="listBusy && listEmpty" :rows="5" animated class="inbox-ws-skeleton" />
      <FsusInboxEmptyState v-else-if="listEmpty && !listError" :key="hasEmptyListActions ? 'with-actions' : 'plain'" class="inbox-ws-empty-state" v-bind="{ role: 'status' }">
        <p class="inbox-ws-empty-title">{{ emptyListTitle }}</p>
        <p v-if="emptyListDescription" class="inbox-ws-empty-desc">{{ emptyListDescription }}</p>
        <slot v-if="hasEmptyListActions" name="empty-list-actions" />
      </FsusInboxEmptyState>
      <FsusConversationList v-else-if="!listEmpty" v-bind="{ 'aria-label': listLabel }"><slot name="list-items" /></FsusConversationList>
      <div v-if="hasMore" class="inbox-ws-list-footer">
        <FsusButton native-type="button" variant="ghost" :loading="moreLoading" @click="emit('load-more')">{{ moreLabel }}</FsusButton>
      </div>
    </div>

    <div class="inbox-ws-detail-pane" role="region" :aria-label="detailLabel">
      <FsusThreadPanel v-if="hasThread" :key="threadKey" ref="threadPanelRef" class="inbox-ws-thread"
        v-bind="{ 'aria-labelledby': threadHeadingId, 'aria-busy': threadBusy }">
        <header class="inbox-ws-thread-header">
          <FsusButton v-if="showBack" class="inbox-ws-back-btn" native-type="button" variant="ghost" size="sm" :disabled="backDisabled" @click="emit('back')">{{ backLabel }}</FsusButton>
          <component :is="threadTitleTag" :id="threadHeadingId" class="inbox-ws-thread-title" tabindex="-1">{{ threadTitle }}</component>
          <div class="inbox-ws-thread-actions"><slot name="thread-actions" /></div>
        </header>
        <div class="inbox-ws-thread-context">
          <FsusConversationContextBar class="inbox-ws-context-bar"><slot name="thread-context" /></FsusConversationContextBar>
          <slot name="thread-context-extra" />
        </div>
        <div class="inbox-ws-thread-messages">
          <div v-if="hasEarlier" class="inbox-ws-earlier">
            <FsusButton native-type="button" variant="ghost" :loading="earlierLoading" @click="emit('load-earlier')">{{ earlierLabel }}</FsusButton>
          </div>
          <FsusMessageTimeline>
            <FsusMessageBubble v-for="message in messages" :key="message.id" class="inbox-ws-message" v-bind="{ 'data-kind': message.variant }"
              :direction="message.variant === 'self' ? 'outgoing' : 'incoming'" :sender="message.author">
              <p class="inbox-ws-message-meta">{{ message.meta }}</p>
              <p class="inbox-ws-message-body">{{ message.body }}</p>
            </FsusMessageBubble>
          </FsusMessageTimeline>
        </div>
        <div v-if="showComposerSlot" class="inbox-ws-composer-stack">
          <form v-if="replyEnabled" @submit.prevent="emit('submit-reply')">
            <FsusReplyComposerShell>
              <div class="inbox-ws-reply-field">
                <label :for="replyInputId">{{ replyLabel }}</label>
                <FsusInput :id="replyInputId" type="textarea" :rows="2" :model-value="replyModel" :placeholder="replyPlaceholder"
                  :disabled="replyDisabled" @update:model-value="value => emit('update:replyModel', String(value))" />
              </div>
              <div class="inbox-ws-composer-actions">
                <FsusButton variant="primary" native-type="submit" :disabled="replyDisabled || !replyModel.trim()" :loading="replyPending">{{ replySubmitLabel }}</FsusButton>
              </div>
            </FsusReplyComposerShell>
          </form>
          <p v-else-if="closedNote" class="inbox-ws-closed-note">{{ closedNote }}</p>
          <slot name="composer-extra" />
        </div>
      </FsusThreadPanel>

      <div v-else-if="hasSelection" class="inbox-ws-detail-loading" :aria-busy="threadBusy">
        <div v-if="detailLoadingTitle || showDetailLoadingBack" class="inbox-ws-detail-loading-header">
          <FsusButton v-if="showDetailLoadingBack" native-type="button" variant="ghost" :disabled="backDisabled" @click="emit('back')">{{ backLabel }}</FsusButton>
          <span v-if="detailLoadingTitle" class="inbox-ws-detail-loading-title">{{ detailLoadingTitle }}</span>
        </div>
        <FsusSkeleton :rows="6" animated class="inbox-ws-skeleton" />
      </div>
      <FsusEmptySelectionState v-else class="inbox-ws-empty-selection" v-bind="({ role: 'status' } as HTMLAttributes)">
        <p class="inbox-ws-empty-title">{{ emptySelectionTitle }}</p>
        <p v-if="emptySelectionDescription" class="inbox-ws-empty-desc">{{ emptySelectionDescription }}</p>
      </FsusEmptySelectionState>
    </div>
  </FsusInboxLayout>
</template>

<style scoped>
.inbox-ws-shell { display: grid; min-inline-size: 0; border: 1px solid var(--fsus-border-light); border-radius: var(--fsus-radius-panel); overflow: clip; }
.inbox-ws-list-pane, .inbox-ws-detail-loading { display: grid; align-content: start; min-inline-size: 0; }
.inbox-ws-detail-pane { display: flex; flex-direction: column; min-inline-size: 0; min-block-size: 0; background: var(--fsus-paper); }
.inbox-ws-empty-selection { margin: auto; }
.inbox-ws-empty-title { margin: 0; font-size: var(--fsus-typography-body-lg-size); font-weight: var(--fsus-typography-weight-medium); color: var(--fsus-ink); line-height: 1.4; }
.inbox-ws-empty-desc { margin: 0; font-size: var(--fsus-typography-caption-md-size); color: var(--fsus-color-text-muted); line-height: 1.55; max-inline-size: 24rem; }
.inbox-ws-toolbar { display: grid; gap: var(--fsus-space-2); padding: var(--fsus-space-3); border-block-end: 1px solid var(--fsus-border-light); background: var(--fsus-color-surface-raised); }
.inbox-ws-skeleton { padding: var(--fsus-space-4); }
.inbox-ws-list-footer, .inbox-ws-earlier { display: flex; justify-content: center; padding: var(--fsus-space-2) var(--fsus-space-3); }
.inbox-ws-thread { display: grid; grid-template-rows: auto auto minmax(10rem, 1fr) auto; flex: 1; block-size: 100%; min-block-size: 0; }
.inbox-ws-thread-header { display: flex; flex-wrap: wrap; align-items: safe center; gap: var(--fsus-space-2) var(--fsus-space-3); padding: var(--fsus-space-3) var(--fsus-space-4); }
.inbox-ws-back-btn { flex: 0 0 auto; }
.inbox-ws-thread-title { flex: 1 1 12rem; min-inline-size: 0; margin: 0; font-size: var(--fsus-typography-body-lg-size); font-weight: var(--fsus-typography-weight-medium); line-height: 1.4; overflow-wrap: break-word; }
.inbox-ws-thread-actions { display: flex; gap: var(--fsus-space-2); margin-inline-start: auto; }
.inbox-ws-thread-messages { display: flex; flex-direction: column; min-block-size: 0; }
.inbox-ws-context-bar { display: flex; flex-wrap: wrap; align-items: safe center; justify-content: flex-start; gap: var(--fsus-space-2); padding: var(--fsus-space-3) var(--fsus-space-4); border-block: 1px solid var(--fsus-border-light); }
.inbox-ws-message[data-kind='system'], .inbox-ws-message[data-kind='muted'] { color: var(--fsus-color-text-muted); }
.inbox-ws-message-meta { margin: 0 0 var(--fsus-space-1); color: var(--fsus-color-text-muted); font-size: var(--fsus-typography-caption-sm-size); }
.inbox-ws-message-body { margin: 0; white-space: pre-wrap; overflow-wrap: break-word; }
.inbox-ws-composer-stack { display: grid; container: inbox-composer / inline-size; min-inline-size: 0; }
.inbox-ws-composer-actions { display: flex; justify-content: flex-end; margin-block-start: var(--fsus-space-2); }
.inbox-ws-reply-field { display: grid; gap: var(--fsus-space-2); }
.inbox-ws-reply-field label { font-size: var(--fsus-typography-caption-md-size); font-weight: 500; color: var(--fsus-form-readable-text); line-height: 1.4; }
.inbox-ws-closed-note { margin: 0; padding: var(--fsus-space-3) var(--fsus-space-4); border-block-start: 1px solid var(--fsus-border-light); color: var(--fsus-color-text-muted); font-size: var(--fsus-typography-caption-md-size); line-height: 1.5; }
.inbox-ws-detail-loading-header { display: flex; align-items: safe center; gap: var(--fsus-space-2); padding: var(--fsus-space-3); border-block-end: 1px solid var(--fsus-border-light); }
.inbox-ws-detail-loading-title { color: var(--fsus-color-text-primary); font-size: var(--fsus-typography-body-lg-size); font-weight: var(--fsus-typography-weight-medium); line-height: 1.35; overflow-wrap: break-word; }
@media (max-width: 760px) {
  .inbox-ws-shell[data-selected='true'] > .inbox-ws-list-pane, .inbox-ws-shell[data-selected='false'] > .inbox-ws-detail-pane { display: none; }
  .inbox-ws-thread-title { flex: 1 1 100%; }
}
@media (min-width: 761px) {
  .inbox-ws-shell { block-size: clamp(36rem, calc(100dvh - 13rem), 48rem); grid-template-columns: minmax(15rem, 36%) minmax(0, 1fr); grid-template-rows: minmax(0, 1fr); }
  .inbox-ws-list-pane { overflow-y: auto; border-inline-end: 1px solid var(--fsus-border-light); background: var(--fsus-paper); }
  .inbox-ws-detail-pane { overflow-y: auto; }
  .inbox-ws-thread-messages { overflow-y: auto; }
}
@media (min-width: 1024px) { .inbox-ws-shell { grid-template-columns: minmax(18.5rem, 21rem) minmax(0, 1fr); } }
</style>
