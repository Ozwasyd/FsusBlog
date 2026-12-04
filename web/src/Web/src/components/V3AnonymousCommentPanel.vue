<script setup lang="ts">
import type { HTMLAttributes } from 'vue'
import { computed, onBeforeUnmount, reactive, ref, shallowRef, watch } from 'vue'
import {
  FsusAlert, FsusButton, FsusCopyableDetail, FsusInlineActions, FsusInput, FsusTag,
} from '@ozwasyd/fsusui'
import { v3ModerationApi, type V3PublicCommentPolicy } from '../../../Contracts/v3-moderation'
import {
  acquireBlindRsaCredential, deriveArticleNullifierHex, generateEd25519MgmtKeypair,
  signAnonMgmtChallenge, v3ZkCommentsApi,
  type V3AnonCredentialRoot, type V3Ed25519Keypair, type V3UnblindedCredential,
} from '../../../Contracts/v3-zk-comments'
import { currentSession } from '../session'
import { t } from '../siteLocale'

const props = defineProps<{ articleId: number; initiallyExpanded?: boolean }>()
const emit = defineEmits<{ published: [] }>()

const expanded = ref(Boolean(props.initiallyExpanded))
const policy = shallowRef<V3PublicCommentPolicy | null>(null)
const credRoot = shallowRef<V3AnonCredentialRoot | null>(null)
const credential = shallowRef<V3UnblindedCredential | null>(null)
const busy = ref(false)
const statusMessage = ref('')
const errorMessage = ref('')

const postForm = reactive({ displayName: '', body: '' })
const receipt = shallowRef<{ commentId: number; moderationStatus: number; keypair: V3Ed25519Keypair } | null>(null)
const mgmtForm = reactive({ commentId: '', editBody: '', appealReason: '' })
const mgmtStatusText = ref('')

let loadCtrl: AbortController | undefined
const hasSession = computed(() => Boolean(currentSession.value && currentSession.value.expiresAt > Date.now()))
const allowAnonymous = computed(() => {
  if (!policy.value) return false
  if (!policy.value.globalEnabled || !policy.value.allowAnonymous) return false
  if (policy.value.articleAllowAnonymous === false) return false
  if (policy.value.articleMode === 'closed' || policy.value.articleMode === 'disabled') return false
  return true
})
const ed25519Supported = computed(() => typeof crypto !== 'undefined' && typeof crypto.subtle !== 'undefined')

async function loadPolicy(articleId: number) {
  loadCtrl?.abort()
  const ctrl = loadCtrl = new AbortController()
  try {
    const [pol, root] = await Promise.all([
      v3ModerationApi.publicCommentPolicy(articleId, ctrl.signal),
      v3ZkCommentsApi.root(ctrl.signal),
    ])
    if (ctrl.signal.aborted) return
    policy.value = pol
    credRoot.value = root
  } catch {
    if (!ctrl.signal.aborted) {
      policy.value = null
      credRoot.value = null
    }
  }
}

watch(() => props.articleId, id => {
  receipt.value = null
  mgmtStatusText.value = ''
  statusMessage.value = ''
  errorMessage.value = ''
  void loadPolicy(id)
}, { immediate: true })

onBeforeUnmount(() => loadCtrl?.abort())

async function obtainCredential() {
  if (busy.value) return
  if (!hasSession.value) {
    errorMessage.value = t('comment.anon.signInRequired')
    return
  }
  busy.value = true
  errorMessage.value = ''
  statusMessage.value = ''
  try {
    credential.value = await acquireBlindRsaCredential()
    statusMessage.value = t('comment.anon.acquired', { epoch: credential.value.epoch })
  } catch {
    errorMessage.value = t('comment.anon.failed')
  } finally {
    busy.value = false
  }
}

async function submitAnonymous() {
  if (busy.value || !credential.value || !postForm.body.trim()) return
  busy.value = true
  errorMessage.value = ''
  statusMessage.value = ''
  try {
    const scope = `comment:v1:article:${props.articleId}:top`
    const nullifierHash = await deriveArticleNullifierHex(
      credential.value.credentialMessage,
      props.articleId,
      credential.value.epoch,
    )
    const ticketRes = await v3ZkCommentsApi.requestAnonymousTicket({
      articleId: props.articleId,
      scope,
      nullifierHash,
      epoch: credential.value.epoch,
      credentialMessage: credential.value.credentialMessage,
      credentialSignatureHex: credential.value.credentialSignatureHex,
    })
    const keypair = await generateEd25519MgmtKeypair()
    const posted = await v3ZkCommentsApi.submitAnonymousComment({
      ticket: ticketRes.ticket,
      body: postForm.body.trim(),
      displayName: postForm.displayName.trim() || undefined,
      managementPublicKeyHex: keypair.publicKeyHex,
    })
    receipt.value = { commentId: posted.commentId, moderationStatus: posted.moderationStatus, keypair }
    mgmtForm.commentId = String(posted.commentId)
    postForm.body = ''
    statusMessage.value = t('comment.anon.submitted', { id: posted.commentId, status: posted.moderationStatus })
    if (posted.moderationStatus === 1) emit('published')
  } catch {
    errorMessage.value = t('comment.anon.failed')
  } finally {
    busy.value = false
  }
}

async function runMgmtAction(purpose: 'status' | 'edit' | 'delete' | 'appeal') {
  const active = receipt.value
  const cid = Number(mgmtForm.commentId || active?.commentId)
  if (busy.value || !active || !Number.isInteger(cid) || cid <= 0) return
  busy.value = true
  errorMessage.value = ''
  mgmtStatusText.value = ''
  try {
    const ch = await v3ZkCommentsApi.mgmtChallenge(cid, purpose)
    if (purpose === 'status') {
      const sig = await signAnonMgmtChallenge(active.keypair.privateKeyJwk, cid, ch.nonce, 'status')
      const res = await v3ZkCommentsApi.mgmtStatus(cid, ch.nonce, sig)
      mgmtStatusText.value = t('comment.anon.mgmtStatus', {
        id: res.commentId,
        status: res.deleted ? 'deleted' : res.moderationStatus,
        version: res.version,
      })
    } else if (purpose === 'edit' && mgmtForm.editBody.trim()) {
      const text = mgmtForm.editBody.trim()
      const sig = await signAnonMgmtChallenge(active.keypair.privateKeyJwk, cid, ch.nonce, text)
      await v3ZkCommentsApi.mgmtEdit(cid, ch.nonce, sig, text)
      mgmtStatusText.value = t('comment.editSubmitted')
    } else if (purpose === 'delete') {
      const sig = await signAnonMgmtChallenge(active.keypair.privateKeyJwk, cid, ch.nonce, 'delete')
      await v3ZkCommentsApi.mgmtDelete(cid, ch.nonce, sig)
      mgmtStatusText.value = t('comment.deleted')
      emit('published')
    } else if (purpose === 'appeal' && mgmtForm.appealReason.trim().length >= 10) {
      const reason = mgmtForm.appealReason.trim()
      const sig = await signAnonMgmtChallenge(active.keypair.privateKeyJwk, cid, ch.nonce, reason)
      await v3ZkCommentsApi.mgmtAppeal(cid, ch.nonce, sig, reason)
      mgmtStatusText.value = t('comment.confirmed')
    }
  } catch {
    errorMessage.value = t('comment.anon.failed')
  } finally {
    busy.value = false
  }
}
</script>

<template>
  <div v-if="allowAnonymous && ed25519Supported" class="v3-anon-panel">
    <div class="v3-anon-toggle">
      <FsusButton
        native-type="button"
        variant="ghost"
        v-bind="({ 'aria-expanded': expanded, 'aria-controls': 'v3-anon-comment-body' }) as HTMLAttributes"
        @click="expanded = !expanded"
      >
        {{ expanded ? t('comment.anon.close') : t('comment.anon.open') }}
      </FsusButton>
      <FsusTag v-if="credRoot" size="sm" tone="info">ZK / RFC 9474</FsusTag>
    </div>

    <section v-if="expanded" id="v3-anon-comment-body" class="v3-anon-body" aria-labelledby="v3-anon-heading">
      <h3 id="v3-anon-heading" class="v3-anon-heading">{{ t('comment.anon.heading') }}</h3>
      <p v-if="credRoot" class="v3-anon-hint">
        {{ t('comment.anon.rootInfo', { circuit: credRoot.circuitId, epoch: credRoot.epoch, members: credRoot.memberCount, rev: credRoot.revocationVersion }) }}
      </p>

      <FsusAlert v-if="errorMessage" :title="errorMessage" tone="danger" :closable="false" show-icon />
      <FsusAlert v-if="statusMessage" :title="statusMessage" tone="success" :closable="false" show-icon />

      <div class="v3-anon-step">
        <p class="v3-anon-hint">{{ hasSession ? t('comment.anon.acquireHint') : t('comment.anon.needLogin') }}</p>
        <FsusInlineActions v-bind="({ 'data-fsus-density': 'compact' }) as HTMLAttributes">
          <FsusButton native-type="button" :disabled="!hasSession" :loading="busy" @click="obtainCredential">
            {{ t('comment.anon.acquire') }}
          </FsusButton>
          <FsusTag v-if="credential" size="sm" tone="success">Epoch #{{ credential.epoch }}</FsusTag>
        </FsusInlineActions>
      </div>

      <form v-if="credential" class="v3-anon-form" @submit.prevent="submitAnonymous">
        <div class="v3-anon-field">
          <label for="v3-anon-alias">{{ t('comment.anon.displayName') }}</label>
          <FsusInput id="v3-anon-alias" :model-value="postForm.displayName" @update:model-value="v => postForm.displayName = String(v)" :maxlength="48" />
        </div>
        <div class="v3-anon-field">
          <label for="v3-anon-text">{{ t('comment.anon.bodyLabel') }}</label>
          <FsusInput
            id="v3-anon-text"
            :model-value="postForm.body" @update:model-value="v => postForm.body = String(v)"
            type="textarea"
            :placeholder="t('comment.anon.bodyPlaceholder')"
            v-bind="{ rows: 3, maxlength: 1000, required: true }"
          />
        </div>
        <FsusInlineActions v-bind="({ 'data-fsus-density': 'compact' }) as HTMLAttributes">
          <FsusButton native-type="submit" variant="primary" :loading="busy" :disabled="!postForm.body.trim()">
            {{ t('comment.anon.submit') }}
          </FsusButton>
        </FsusInlineActions>
      </form>

      <div v-if="receipt" class="v3-anon-mgmt">
        <h4 class="v3-anon-subheading">{{ t('comment.anon.mgmtHeading') }}</h4>
        <p class="v3-anon-hint">{{ t('comment.anon.keySaved', { id: receipt.commentId }) }}</p>
        <FsusCopyableDetail label="Ed25519 Management Keypair (keep private)" :value="JSON.stringify({ commentId: receipt.commentId, ...receipt.keypair })" />
        <FsusInlineActions v-bind="({ 'data-fsus-density': 'compact' }) as HTMLAttributes">
          <FsusButton native-type="button" variant="ghost" :loading="busy" @click="runMgmtAction('status')">{{ t('comment.anon.checkStatus') }}</FsusButton>
          <FsusButton native-type="button" variant="danger" :loading="busy" @click="runMgmtAction('delete')">{{ t('comment.anon.delete') }}</FsusButton>
        </FsusInlineActions>
        <p v-if="mgmtStatusText" class="v3-anon-hint" role="status">{{ mgmtStatusText }}</p>
        <div class="v3-anon-field">
          <label for="v3-anon-edit">{{ t('comment.anon.edit') }}</label>
          <FsusInput id="v3-anon-edit" :model-value="mgmtForm.editBody" @update:model-value="v => mgmtForm.editBody = String(v)" :placeholder="t('comment.anon.editPlaceholder')" />
          <FsusInlineActions v-bind="({ 'data-fsus-density': 'compact' }) as HTMLAttributes">
            <FsusButton native-type="button" :disabled="!mgmtForm.editBody.trim() || busy" @click="runMgmtAction('edit')">{{ t('comment.anon.edit') }}</FsusButton>
          </FsusInlineActions>
        </div>
        <div class="v3-anon-field">
          <label for="v3-anon-appeal">{{ t('comment.anon.appeal') }}</label>
          <FsusInput id="v3-anon-appeal" :model-value="mgmtForm.appealReason" @update:model-value="v => mgmtForm.appealReason = String(v)" :placeholder="t('comment.anon.appealPlaceholder')" />
          <FsusInlineActions v-bind="({ 'data-fsus-density': 'compact' }) as HTMLAttributes">
            <FsusButton native-type="button" :disabled="mgmtForm.appealReason.trim().length < 10 || busy" @click="runMgmtAction('appeal')">{{ t('comment.anon.appeal') }}</FsusButton>
          </FsusInlineActions>
        </div>
      </div>
    </section>
  </div>
</template>

<style scoped>
.v3-anon-panel { margin-block-start: var(--fsus-space-4); padding-block-start: var(--fsus-space-3); border-block-start: 1px solid var(--fsus-border); }
.v3-anon-toggle { display: flex; flex-wrap: wrap; align-items: center; gap: var(--fsus-space-2); }
.v3-anon-body, .v3-anon-form, .v3-anon-step, .v3-anon-mgmt { display: grid; gap: var(--fsus-space-3); margin-block-start: var(--fsus-space-3); }
.v3-anon-heading { margin: 0; font-size: var(--fsus-typography-body-md-size); font-weight: 600; }
.v3-anon-subheading { margin: 0; font-size: var(--fsus-typography-body-md-size); font-weight: 600; }
.v3-anon-hint { margin: 0; color: var(--fsus-color-text-quiet); font-size: var(--fsus-typography-caption-md-size); line-height: 1.5; }
.v3-anon-field { display: grid; gap: var(--fsus-space-1); }
.v3-anon-field label { font-size: var(--fsus-typography-caption-md-size); font-weight: 500; color: var(--fsus-color-text-primary); }
.v3-anon-mgmt { padding-block-start: var(--fsus-space-3); border-block-start: 1px solid var(--fsus-border); }
</style>
