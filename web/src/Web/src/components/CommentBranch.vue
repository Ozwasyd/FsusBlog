<script setup lang="ts">
import { siteLocale, t, type MessageKey } from '../siteLocale'
import { computed, inject, onBeforeUnmount, ref, shallowRef, watch } from 'vue'
import { RouterLink } from 'vue-router'
import { FsusAlert, FsusButton, FsusDialog, FsusTag } from '@ozwasyd/fsusui'
import { comments, type CommentNode } from '../../../Contracts/comment-read'
import { deleteOwnComment } from '../../../Contracts/comment-author'
import { ApiError } from '../../../Contracts/client'
import { currentSession, identityEpoch } from '../session'
import { getMediumShortDateTimeFormatter } from '../dateFormatCache'
import { commentAuthorDelete, commentAuthorEdit, commentReply, commentReport, useCommentAuthorEligibility } from './commentAuthorActions'

const props = defineProps<{
  articleId: number; node: CommentNode; preview?: CommentNode[]; target?: string; contextOnly?: boolean
  canDelete?: boolean; previewDeletions?: ReadonlySet<string>; canEdit?: boolean; previewEdits?: ReadonlySet<string>; threadOpen: boolean
}>()
const children = shallowRef(props.preview ?? [])
const expanded = ref(children.value.length > 0)
const next = ref<string | null>(props.node.moreChildren ? children.value.at(-1)?.id ?? null : null)
const done = ref(!props.node.moreChildren)
const loading = ref(false)
const failed = ref(false)
const removing = ref(false)
const confirmRemoval = ref(false)
const removalError = ref<MessageKey | ''>('')
const notifyDeleted = inject(commentAuthorDelete)
const openEditor = inject(commentAuthorEdit)
const reply = inject(commentReply)
const report = inject(commentReport)
const previewIds = new Set(props.preview?.map(node => node.id))
const authorActions = useCommentAuthorEligibility(() => props.articleId,
  computed(() => expanded.value ? children.value.filter(node => !previewIds.has(node.id)) : []))
let request: AbortController | undefined
let removal: AbortController | undefined
const createdAt = new Date(props.node.createdAt).toISOString()
const displayTime = computed(() => getMediumShortDateTimeFormatter(siteLocale.value).format(props.node.createdAt))
const showReplyToggle = computed(() => !props.contextOnly && props.node.childCount > 0)
const showReplyAction = computed(() => Boolean(reply?.available.value && props.threadOpen && !props.node.deleted && props.node.depth < 32))
const showEditAction = computed(() => Boolean(props.canEdit && !props.node.deleted && openEditor))
const showDeleteAction = computed(() => Boolean(props.canDelete && !props.node.deleted))
const showReportAction = computed(() => Boolean(report?.available.value && !props.node.deleted))
const hasActions = computed(() => showReplyToggle.value || showReplyAction.value || showEditAction.value || showDeleteAction.value || showReportAction.value)
const officialBadge = computed(() => {
  if (props.node.deleted) return null
  if (props.node.author.badge === 'author') return { label: t('comment.badgeAuthor'), tone: 'info' as const }
  if (props.node.author.badge === 'admin') return { label: t('comment.badgeAdmin'), tone: 'neutral' as const }
  return null
})

onBeforeUnmount(() => {
  request?.abort()
  removal?.abort()
})

watch([identityEpoch, () => currentSession.value?.siteSessionId, () => props.articleId, () => props.node.id], () => {
  removal?.abort()
  removal = undefined
  removing.value = false
  confirmRemoval.value = false
  removalError.value = ''
}, { flush: 'sync' })

async function removeOwn() {
  const session = currentSession.value
  const id = props.node.id
  if (!props.canDelete || !session?.siteSessionId || session.expiresAt <= Date.now() || removing.value) return
  const controller = new AbortController()
  removal = controller
  const epoch = identityEpoch.value
  removing.value = true
  removalError.value = ''
  try {
    confirmRemoval.value = false
    await deleteOwnComment(id, session.siteSessionId, controller.signal)
    if (!controller.signal.aborted && identityEpoch.value === epoch && currentSession.value?.siteSessionId === session.siteSessionId)
      notifyDeleted?.(id)
  } catch (error) {
    if (!controller.signal.aborted && identityEpoch.value === epoch && currentSession.value?.siteSessionId === session.siteSessionId)
      removalError.value = error instanceof ApiError && error.status === 409
        ? 'comment.deleteChanged' : 'comment.deleteUnconfirmed'
  } finally {
    if (removal === controller) {
      removal = undefined
      removing.value = false
    }
  }
}

async function more() {
  if (done.value || loading.value || children.value.length >= 300) return
  const controller = new AbortController()
  request = controller
  loading.value = true
  failed.value = false
  try {
    const page = await comments.children(props.articleId, props.node, next.value, controller.signal)
    if (controller.signal.aborted) return
    const existing = new Set(children.value.map(node => node.id))
    children.value = [...children.value, ...page.items.filter(node => !existing.has(node.id))].slice(0, 300)
    next.value = page.cursor
    done.value = page.cursor === null
  } catch {
    if (!controller.signal.aborted) failed.value = true
  } finally {
    if (!controller.signal.aborted) loading.value = false
  }
}

function toggle(show = !expanded.value) {
  if (props.contextOnly || props.node.childCount === 0) return
  expanded.value = show
  if (show && children.value.length === 0) void more()
}
</script>

<template>
  <li class="comment-node">
    <article :id="`comment-${node.id}`" class="comment-article"
      :class="{ 'is-target': node.id === target, 'is-deleted': node.deleted }"
      :tabindex="node.id === target ? -1 : undefined"
      @keydown.right.self.prevent="toggle(true)" @keydown.left.self.prevent="toggle(false)">
      <header class="comment-byline">
        <div class="comment-identity">
          <strong class="comment-author" :class="{ 'is-muted': node.author.mode !== 'public' || node.deleted }">{{ node.author.displayName }}</strong>
          <FsusTag v-if="officialBadge" class="comment-official-badge" size="sm" variant="subtle" :tone="officialBadge.tone">{{ officialBadge.label }}</FsusTag>
          <span v-if="node.author.mode !== 'public' && !node.deleted" class="comment-badge">{{ t('comment.anonymous') }}</span>
          <span v-if="node.replyToAuthor" class="comment-reply-target">{{ t('comment.replyTo', { name: node.replyToAuthor.displayName }) }}</span>
          <span v-if="node.edited" class="comment-meta-note">{{ t('comment.edited') }}</span>
        </div>
        <RouterLink class="comment-time-link" :to="{ hash: `#comment-${node.id}` }" :aria-label="t('comment.permalink')">
          <time :datetime="createdAt">{{ displayTime }}</time>
        </RouterLink>
      </header>
      <p class="comment-text" :lang="node.author.language">{{ node.content }}</p>
      <p v-if="removalError" class="comment-error" role="alert">{{ t(removalError) }}</p>
      <footer v-if="hasActions" class="comment-actions">
        <FsusButton v-if="showReplyAction" class="comment-action" variant="ghost" size="sm" @click="reply?.start(node)">{{ t('comment.reply') }}</FsusButton>
        <FsusButton v-if="showReplyToggle" class="comment-action" variant="ghost" size="sm"
          v-bind="{ 'aria-expanded': expanded, 'aria-controls': `comment-replies-${node.id}` }" @click="toggle()">
          {{ expanded ? t('comment.hideReplies') : t('comment.showReplies', { count: node.childCount }) }}
        </FsusButton>
        <FsusButton v-if="showEditAction" class="comment-action" variant="ghost" size="sm" @click="openEditor?.(node)">{{ t('comment.editMine') }}</FsusButton>
        <FsusButton v-if="showDeleteAction" class="comment-action comment-action--danger" variant="ghost" size="sm" :loading="removing" @click="confirmRemoval = true">
          {{ t('comment.deleteMine') }}
        </FsusButton>
        <FsusButton v-if="showReportAction" class="comment-action" variant="ghost" size="sm" @click="report?.start(node)">{{ t('comment.report') }}</FsusButton>
      </footer>
      <FsusDialog v-if="showDeleteAction && confirmRemoval" v-model:open="confirmRemoval" :title="t('comment.deleteTitle')"
        :close-on-click-backdrop="false" width="min(calc(100vw - 2rem), 28rem)">
        <p>{{ t('comment.deleteNotice') }}</p>
        <template #footer>
          <FsusButton native-type="button" @click="confirmRemoval = false">{{ t('comment.keep') }}</FsusButton>
          <FsusButton native-type="button" variant="danger" @click="removeOwn">{{ t('comment.delete') }}</FsusButton>
        </template>
      </FsusDialog>
      <div v-if="showReplyToggle" v-show="expanded" :id="`comment-replies-${node.id}`" class="comment-replies">
        <ol v-if="children.length > 0" class="comment-children" :class="{ 'is-deep': node.depth >= 3 }" role="list">
          <CommentBranch v-for="child in children" :key="child.id" :article-id="articleId" :node="child" :target="target"
            :can-delete="previewDeletions?.has(child.id) || authorActions.deletable.has(child.id)"
            :can-edit="previewEdits?.has(child.id) || authorActions.editable.has(child.id)" :thread-open="threadOpen" />
        </ol>
        <FsusAlert v-if="failed" class="comment-replies-alert" tone="danger" :title="t('comment.repliesFailed')" :closable="false" :show-icon="false" />
        <FsusButton v-if="!done && children.length < 300" class="comment-action comment-replies-more" variant="ghost" size="sm" :loading="loading" @click="more">
          {{ failed ? t('comment.retryReplies') : t('comment.moreReplies') }}
        </FsusButton>
        <p v-if="!done && children.length >= 300" class="comment-limit-note" role="status">{{ t('comment.branchLimit') }}</p>
      </div>
    </article>
  </li>
</template>

<style scoped src="./comment-branch.css"></style>
