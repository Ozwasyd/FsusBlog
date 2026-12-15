<script setup lang="ts">
import type { HTMLAttributes } from 'vue'
import { computed, onBeforeUnmount, ref, shallowRef, watch } from 'vue'
import { RouterLink, useRoute } from 'vue-router'
import { FsusAlert, FsusButton, FsusCheckbox, FsusFormItem, FsusInput, FsusRadioButton, FsusRadioGroup } from '@ozwasyd/fsusui'
import { ApiError } from '../../contracts/client'
import { commentEligibility } from '../../contracts/comment-eligibility'
import { passkeyAvailable } from '../../contracts/passkey-availability'
import { v3ModerationApi, type V3PublicCommentPolicy } from '../../contracts/v3-moderation'
import type { PublicCommentEligibility } from '../../contracts/wire-records-public.generated'
import { currentSession, identityEpoch } from '../session'
import { t, type MessageKey } from '../siteLocale'
import AnonymousCommentReceipts from './AnonymousCommentReceipts.vue'
import {
  acquireFreshAnonymousCredential,
  getCachedCredentialForArticle,
  invalidateAnonymousCredential,
  loadArticleAnonymousReceipts,
  markCredentialUsedForArticle,
  saveAnonymousReceipt,
  warmAnonymousCredential,
  type StoredAnonymousReceipt,
} from './anonymousCommentSession'

export type CommentIdentityMode = 'public' | 'anonymous'

const props = defineProps<{
  articleId: number
  publication: bigint
  writeEnabled?: boolean
  reply?: { id: string; name: string }
  initialMode?: CommentIdentityMode
}>()

const emit = defineEmits<{ availability: [value: boolean]; cancel: []; published: [isReply: boolean] }>()
const route = useRoute()

const eligibility = shallowRef<PublicCommentEligibility & { canReply: boolean; powExempt: boolean }>()
const eligibilityLoaded = ref(false)
const anonPolicy = shallowRef<V3PublicCommentPolicy | null>(null)
const directPublish = computed(() => Boolean(eligibility.value?.powExempt))
const mode = ref<CommentIdentityMode>(props.initialMode ?? 'public')
const userPickedMode = ref(false)
const body = ref('')
const anonAlias = ref('')
const confirm = ref(false)
const pending = ref(false)
const submitPhase = ref<'idle' | 'credential' | 'submitting'>('idle')
const anonCredState = ref<'idle' | 'preparing' | 'ready'>('idle')
const result = ref<MessageKey | ''>('')
const problem = ref<MessageKey | ''>('')
const candidate = shallowRef<{ body: string; id: string }>()
const canSignIn = ref(false)
const articleReceipts = shallowRef<StoredAnonymousReceipt[]>([])

const utf8 = new TextEncoder()
const hasReaderSession = computed(() => Boolean(currentSession.value && currentSession.value.expiresAt > Date.now()))
const pqSupported = computed(() => typeof WebAssembly !== 'undefined' && typeof crypto !== 'undefined')
const policyAllowsAnonymous = computed(() => {
  const pol = anonPolicy.value
  if (!pol) return false
  if (!pol.globalEnabled || !pol.allowAnonymous) return false
  if (pol.articleAllowAnonymous === false) return false
  if (pol.articleMode === 'closed' || pol.articleMode === 'disabled' || pol.articleMode === 'readonly') return false
  return true
})

const canPublic = computed(() => Boolean(eligibility.value))
const canAnonymous = computed(() => hasReaderSession.value && pqSupported.value && policyAllowsAnonymous.value)
const canCompose = computed(() => canPublic.value || (eligibilityLoaded.value && canAnonymous.value))
const showModeSwitch = computed(() => canPublic.value && canAnonymous.value)
const showSignIn = computed(() => Boolean(props.writeEnabled || policyAllowsAnonymous.value) && !hasReaderSession.value && canSignIn.value)
const signInLocation = computed(() => ({ name: 'login', query: { redirect: `${route.path}#article-comments-title` } }))

const trimmedBody = computed(() => body.value.trim())
const bodyValid = computed(() =>
  trimmedBody.value.length > 0 && trimmedBody.value.length <= 1000 && utf8.encode(trimmedBody.value).length <= 4096,
)
const ready = computed(() => {
  if (!bodyValid.value || pending.value) return false
  if (mode.value === 'anonymous') return canAnonymous.value
  return canPublic.value && confirm.value
})

const anonNoteKey = computed<MessageKey>(() => {
  if (anonCredState.value === 'preparing') return 'comment.anon.warming'
  if (anonCredState.value === 'ready') return 'comment.anon.readyHint'
  return 'comment.anon.privacyHint'
})

const submittingTextKey = computed<MessageKey>(() => {
  if (mode.value === 'anonymous') {
    return submitPhase.value === 'credential' ? 'comment.anon.preparingSubmit' : 'comment.anon.submitting'
  }
  return 'comment.submitting'
})

let action: AbortController | undefined
let warmToken = 0
onBeforeUnmount(() => {
  action?.abort()
  warmToken++
})

function resetDraft() {
  action?.abort()
  action = undefined
  pending.value = false
  submitPhase.value = 'idle'
  confirm.value = false
  body.value = ''
  candidate.value = undefined
  result.value = ''
  problem.value = ''
}

function setMode(next: string | number | boolean) {
  if (pending.value) return
  if (next !== 'public' && next !== 'anonymous') return
  if (next === 'public' && !canPublic.value) return
  if (next === 'anonymous' && !canAnonymous.value) return
  userPickedMode.value = true
  mode.value = next
  problem.value = ''
  result.value = ''
}

watch(() => props.initialMode, next => {
  if (!next || pending.value) return
  userPickedMode.value = false
  if (next === 'anonymous' && canAnonymous.value) mode.value = 'anonymous'
  else if (next === 'public' && canPublic.value) mode.value = 'public'
})

watch([canPublic, canAnonymous, eligibilityLoaded], ([pub, anon, loaded]) => {
  const preferred = props.initialMode ?? 'public'
  if (!userPickedMode.value) {
    if (preferred === 'anonymous' && anon) mode.value = 'anonymous'
    else if (pub) mode.value = 'public'
    else if (loaded && anon) mode.value = 'anonymous'
    return
  }
  if (mode.value === 'public' && loaded && !pub && anon) mode.value = 'anonymous'
  else if (mode.value === 'anonymous' && !anon && pub) mode.value = 'public'
}, { immediate: true })

watch(() => props.reply?.id, resetDraft, { flush: 'sync' })

watch(() => props.articleId, async (articleId, _, cleanup) => {
  articleReceipts.value = loadArticleAnonymousReceipts(articleId)
  anonPolicy.value = null
  const controller = new AbortController()
  cleanup(() => controller.abort())
  try {
    const pol = await v3ModerationApi.publicCommentPolicy(articleId, controller.signal)
    if (!controller.signal.aborted) anonPolicy.value = pol
  } catch {
    if (!controller.signal.aborted) anonPolicy.value = null
  }
}, { immediate: true })

watch([() => props.writeEnabled, policyAllowsAnonymous, hasReaderSession], async ([open, anonOpen, signedIn], _, cleanup) => {
  canSignIn.value = false
  if ((!open && !anonOpen) || signedIn) return
  const controller = new AbortController()
  cleanup(() => controller.abort())
  try {
    const available = await passkeyAvailable(controller.signal)
    if (!controller.signal.aborted) canSignIn.value = available
  } catch {
    if (!controller.signal.aborted) canSignIn.value = false
  }
}, { immediate: true })

watch([currentSession, identityEpoch, () => props.articleId, () => props.publication], async ([session], _, cleanup) => {
  const controller = new AbortController()
  cleanup(() => controller.abort())
  resetDraft()
  userPickedMode.value = false
  eligibility.value = undefined
  if (!session || session.expiresAt <= Date.now()) {
    eligibilityLoaded.value = true
    invalidateAnonymousCredential()
    anonCredState.value = 'idle'
    return
  }
  eligibilityLoaded.value = false
  try {
    const value = await commentEligibility(props.articleId, props.publication, controller.signal)
    if (!controller.signal.aborted) eligibility.value = value
  } catch {
    // A reader without an approved public handle may still comment anonymously when allowed.
  } finally {
    if (!controller.signal.aborted) eligibilityLoaded.value = true
  }
}, { immediate: true, flush: 'sync' })

watch([eligibility, canAnonymous, currentSession], ([elig, anon, session]) => {
  const canPublicReply = Boolean(elig?.canReply && session?.siteSessionId && session.expiresAt > Date.now())
  emit('availability', canPublicReply || anon)
}, { immediate: true })

function startAnonymousWarm(articleId: number) {
  const token = ++warmToken
  if (mode.value !== 'anonymous' || !canAnonymous.value) {
    anonCredState.value = 'idle'
    return
  }
  if (getCachedCredentialForArticle(articleId)) {
    anonCredState.value = 'ready'
    return
  }
  anonCredState.value = 'preparing'
  void warmAnonymousCredential(articleId).then(() => {
    if (token === warmToken && mode.value === 'anonymous' && canAnonymous.value) {
      anonCredState.value = 'ready'
    }
  }).catch(() => {
    if (token === warmToken) anonCredState.value = 'idle'
  })
}

watch([mode, canAnonymous, () => props.articleId], ([, , articleId]) => {
  startAnonymousWarm(articleId)
}, { immediate: true })

watch(trimmedBody, text => {
  if (text.length > 0 && mode.value === 'anonymous' && canAnonymous.value && anonCredState.value === 'idle' && !pending.value) {
    startAnonymousWarm(props.articleId)
  }
})

function mapAnonymousError(error: unknown): MessageKey {
  if (error instanceof ApiError) {
    if (error.status === 401) return 'comment.anon.signInRequired'
    if (error.status === 403) return 'comment.anon.blocked'
  }
  return 'comment.anon.failed'
}

async function sendAnonymous(controller: AbortController, epoch: number) {
  const target = props.reply
  const parentId = target && /^[1-9][0-9]*$/.test(target.id) ? Number(target.id) : undefined
  const scope = parentId
    ? `comment:v1:article:${props.articleId}:thread:${parentId}`
    : `comment:v1:article:${props.articleId}:top`
  const text = trimmedBody.value.replaceAll('\r\n', '\n').replaceAll('\r', '\n')

  submitPhase.value = 'credential'
  let credential = await warmAnonymousCredential(props.articleId)
  if (controller.signal.aborted || identityEpoch.value !== epoch) return
  anonCredState.value = 'ready'

  submitPhase.value = 'submitting'
  const { deriveArticleNullifierHex, generateMlDsa65MgmtKeypair, v3ZkCommentsApi } = await import('../../contracts/v3-zk-comments')

  const mintTicket = async (cred: typeof credential) => {
    const nullifierHash = await deriveArticleNullifierHex(cred.credentialMessage, props.articleId, cred.epoch)
    return v3ZkCommentsApi.requestAnonymousTicket({
      articleId: props.articleId,
      scope,
      nullifierHash,
      epoch: cred.epoch,
      credentialMessage: cred.credentialMessage,
      credentialSignatureB64: cred.credentialSignatureB64,
    }, controller.signal)
  }

  let ticketRes: Awaited<ReturnType<typeof mintTicket>>
  try {
    ticketRes = await mintTicket(credential)
  } catch (error) {
    if (error instanceof ApiError && (error.status === 409 || error.status === 401)) {
      submitPhase.value = 'credential'
      anonCredState.value = 'preparing'
      credential = await acquireFreshAnonymousCredential()
      if (controller.signal.aborted || identityEpoch.value !== epoch) return
      anonCredState.value = 'ready'
      submitPhase.value = 'submitting'
      ticketRes = await mintTicket(credential)
    } else {
      throw error
    }
  }

  if (controller.signal.aborted || identityEpoch.value !== epoch) return
  const keypair = await generateMlDsa65MgmtKeypair()
  if (controller.signal.aborted || identityEpoch.value !== epoch) return

  const posted = await v3ZkCommentsApi.submitAnonymousComment({
    ticket: ticketRes.ticket,
    body: text,
    displayName: anonAlias.value.trim() || undefined,
    managementPublicKeyHex: keypair.publicKeyHex,
    ...(parentId ? { parentId } : {}),
  }, controller.signal)

  if (controller.signal.aborted || identityEpoch.value !== epoch) return
  markCredentialUsedForArticle(credential, props.articleId)
  anonCredState.value = 'idle'
  articleReceipts.value = saveAnonymousReceipt({
    articleId: props.articleId,
    commentId: posted.commentId,
    moderationStatus: posted.moderationStatus,
    createdAt: Date.now(),
    keypair,
  })
  body.value = ''
  if (posted.moderationStatus === 1) {
    result.value = ''
    emit('published', Boolean(target))
  } else {
    result.value = target ? 'comment.replySubmitted' : 'comment.submitted'
  }
}

async function sendPublic(controller: AbortController, epoch: number) {
  const session = currentSession.value
  const target = props.reply
  if (!eligibility.value || !session || session.expiresAt <= Date.now()) return
  const reply = target && session.siteSessionId && eligibility.value.canReply
    ? { parent: target.id, session: session.siteSessionId } : undefined
  if (target && !reply) return
  const text = trimmedBody.value.replaceAll('\r\n', '\n').replaceAll('\r', '\n')
  if (candidate.value?.body !== text) candidate.value = { body: text, id: crypto.randomUUID() }

  submitPhase.value = 'submitting'
  const { submitPublicComment } = await import('../../contracts/comment-write')
  const receipt = await submitPublicComment(props.articleId, props.publication, eligibility.value.displayName,
    candidate.value.body, candidate.value.id, controller.signal, reply, eligibility.value.powExempt)
  if (controller.signal.aborted || identityEpoch.value !== epoch) return
  candidate.value = undefined
  body.value = ''
  confirm.value = false
  if (receipt.moderationStatus === 1) {
    result.value = ''
    emit('published', Boolean(target))
  } else {
    result.value = receipt.moderationStatus === 0
      ? target ? 'comment.replySubmitted' : 'comment.submitted'
      : 'comment.confirmed'
  }
}

async function send() {
  if (!ready.value || pending.value) return
  const controller = new AbortController()
  action = controller
  pending.value = true
  problem.value = ''
  result.value = ''
  const epoch = identityEpoch.value
  try {
    if (mode.value === 'anonymous') {
      await sendAnonymous(controller, epoch)
    } else {
      await sendPublic(controller, epoch)
    }
  } catch (error) {
    if (!controller.signal.aborted && identityEpoch.value === epoch) {
      if (mode.value === 'anonymous') {
        problem.value = mapAnonymousError(error)
      } else {
        problem.value = error instanceof ApiError && (error.status === 401 || error.status === 403)
          ? 'comment.submitUnavailable'
          : 'comment.submitFailed'
      }
    }
  } finally {
    if (action === controller) {
      action = undefined
      pending.value = false
      submitPhase.value = 'idle'
    }
  }
}
</script>

<template>
  <div v-if="canCompose || articleReceipts.length" class="public-comment-composer-wrap">
    <form v-if="canCompose" class="public-comment-composer" @submit.prevent="send">
      <div class="public-comment-composer-head">
        <h3>{{ reply ? t('comment.replyTo', { name: reply.name }) : t('comment.leave') }}</h3>
        <FsusRadioGroup
          v-if="showModeSwitch"
          :model-value="mode"
          size="sm"
          name="comment-identity-mode"
          :disabled="pending"
          v-bind="({ 'aria-label': t('comment.mode.label') }) as HTMLAttributes"
          @update:model-value="setMode"
        >
          <FsusRadioButton value="public">{{ t('comment.mode.public') }}</FsusRadioButton>
          <FsusRadioButton value="anonymous">{{ t('comment.mode.anonymous') }}</FsusRadioButton>
        </FsusRadioGroup>
      </div>

      <FsusFormItem :label="reply ? t('comment.reply') : t('comment.bodyLabel')">
        <FsusInput
          :model-value="body"
          type="textarea"
          :placeholder="mode === 'anonymous' ? t('comment.anon.bodyPlaceholder') : undefined"
          v-bind="{ rows: 4, maxlength: 1000 }"
          :disabled="pending"
          @update:model-value="value => body = String(value)"
        />
      </FsusFormItem>

      <template v-if="mode === 'anonymous'">
        <FsusFormItem class="public-comment-alias-field" :label="t('comment.anon.displayName')">
          <FsusInput
            :model-value="anonAlias"
            :placeholder="t('comment.anon.displayNamePlaceholder')"
            :maxlength="48"
            :disabled="pending"
            @update:model-value="value => anonAlias = String(value)"
          />
        </FsusFormItem>
        <p class="public-comment-anon-note">{{ t(anonNoteKey) }}</p>
      </template>

      <FsusCheckbox
        v-else-if="eligibility"
        :model-value="confirm"
        :disabled="pending"
        @update:model-value="value => confirm = value === true"
      >
        {{ t(directPublish ? 'comment.publishDirectlyAs' : 'comment.publishAs', { name: eligibility.displayName }) }}
      </FsusCheckbox>

      <div class="public-comment-composer-actions">
        <FsusButton class="public-comment-btn" variant="primary" native-type="submit" :disabled="!ready" :loading="pending">
          <template v-if="mode === 'anonymous'">
            {{ t(reply ? 'comment.anon.submitReply' : 'comment.anon.submit') }}
          </template>
          <template v-else>
            {{ directPublish ? t(reply ? 'comment.publishReplyDirect' : 'comment.publishDirect') : t('comment.submit') }}
          </template>
        </FsusButton>
        <FsusButton v-if="reply" class="public-comment-btn" native-type="button" :disabled="pending" @click="emit('cancel')">
          {{ t('comment.cancelReply') }}
        </FsusButton>
      </div>

      <p v-if="pending" class="public-comment-status" role="status">{{ t(submittingTextKey) }}</p>
      <p v-if="result" class="public-comment-status" role="status">{{ t(result) }}</p>
      <FsusAlert v-if="problem" :title="t(problem)" tone="danger" :closable="false" :show-icon="false" />
    </form>

    <AnonymousCommentReceipts
      v-if="articleReceipts.length"
      :article-id="articleId"
      :receipts="articleReceipts"
      @updated="next => articleReceipts = next"
      @published="emit('published', false)"
    />
  </div>

  <p v-else-if="showSignIn" class="public-comment-sign-in">
    <span class="muted">{{ t('comment.signInPrompt') }}</span>
    <RouterLink class="public-comment-sign-in-link" :to="signInLocation">{{ t('comment.signInAction') }}</RouterLink>
  </p>
</template>

<style scoped>
.public-comment-composer-wrap { margin-block: 1.5rem 0; }
.public-comment-composer { display: grid; gap: .875rem; }
.public-comment-composer-head { display: flex; flex-wrap: wrap; align-items: center; justify-content: space-between; gap: .75rem; }
.public-comment-composer h3 { margin: 0; color: var(--fsus-ink); font-size: .9375rem; font-weight: 700; }
.public-comment-alias-field { max-inline-size: 20rem; }
.public-comment-anon-note { margin: 0; color: var(--fsus-color-text-quiet); font-size: var(--fsus-typography-caption-md-size); line-height: 1.5; }
.public-comment-composer-actions { display: flex; flex-wrap: wrap; align-items: center; gap: .75rem; }
.public-comment-btn + .public-comment-btn { margin-inline-start: 0; }
.public-comment-status { margin: 0; color: var(--fsus-color-text-quiet); font-size: .875rem; }
.public-comment-sign-in { display: flex; flex-wrap: wrap; align-items: baseline; gap: .25rem .75rem; margin-block: 1rem 0; font-size: .875rem; }
.public-comment-sign-in-link { display: inline-flex; align-items: center; min-block-size: 44px; color: var(--fsus-scholarly-blue); font-weight: 500; text-decoration: none; }
.public-comment-sign-in-link:hover, .public-comment-sign-in-link:focus-visible { text-decoration: underline; text-decoration-thickness: 1px; text-underline-offset: .25em; }
</style>
