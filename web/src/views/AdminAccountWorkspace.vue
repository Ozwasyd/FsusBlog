<script setup lang="ts">
import type { HTMLAttributes, InputHTMLAttributes } from 'vue'
import { computed, defineAsyncComponent, onUnmounted, reactive, ref, shallowRef, watch } from 'vue'
import { useRoute, useRouter } from 'vue-router'
import {
  FsusAlert, FsusButton, FsusDialog, FsusInlineActions, FsusInput,
  FsusKeyValueGrid, FsusKeyValueItem, FsusSettingsSection, FsusTabPane, FsusTabs, FsusTag,
} from '@ozwasyd/fsusui'
import { ApiError } from '../../contracts/aeds'
import type { AdminSession } from '../../contracts/admin-identity'
import { executeAdminHandleRename, requestAdminHandleProof, validAdminHandle, type AdminHandleCommand } from '../../contracts/admin-handle'
import { WireLimits } from '../../contracts/wire-constants.generated'
import { isAdminIdentityTab, type AdminIdentityTab } from '../adminWorkspaceRoutes'
import { refreshSession } from '../session'
import { siteLocale, t, type MessageKey } from '../siteLocale'
import AdminSessionHistory from './AdminSessionHistory.vue'
import SiteDisplayName from './SiteDisplayName.vue'
import SiteSessions from './SiteSessions.vue'

const SiteMfaSection = defineAsyncComponent(() => import('./SiteMfaSection.vue'))
const SitePasskeys = defineAsyncComponent(() => import('./SitePasskeys.vue'))
const SitePqDeviceKeys = defineAsyncComponent(() => import('./SitePqDeviceKeys.vue'))
const SiteRecoveryKey = defineAsyncComponent(() => import('./SiteRecoveryKey.vue'))
const OwnComments = defineAsyncComponent(() => import('./OwnComments.vue'))
const Messages = defineAsyncComponent(() => import('./Messages.vue'))

const props = defineProps<{
  session: AdminSession
  sessionSignal: AbortSignal
  canUsePasskeys: boolean
  busy: boolean
}>()
const emit = defineEmits<{
  'session-lost': [error: unknown]
  'handle-updated': [handle: string]
  'revalidate': []
}>()

const route = useRoute()
const router = useRouter()
const lifetime = new AbortController()

function readQueryTab(): AdminIdentityTab {
  const raw = Array.isArray(route.query.tab) ? route.query.tab[0] : route.query.tab
  return isAdminIdentityTab(raw) ? raw : 'overview'
}

const selected = ref<string | number>(readQueryTab())
const visited = reactive<Record<AdminIdentityTab, boolean>>({
  overview: selected.value === 'overview',
  credentials: selected.value === 'credentials',
  comments: selected.value === 'comments',
  messages: selected.value === 'messages',
})

watch(() => route.query.tab, () => {
  const tab = readQueryTab()
  visited[tab] = true
  if (selected.value !== tab) selected.value = tab
})

watch(selected, value => {
  const tab: AdminIdentityTab = isAdminIdentityTab(value) ? value : 'overview'
  visited[tab] = true
  const currentQueryTab = Array.isArray(route.query.tab) ? route.query.tab[0] : route.query.tab
  const targetQueryTab = tab === 'overview' ? undefined : tab
  if (currentQueryTab === targetQueryTab) return
  const nextQuery = { ...route.query }
  if (targetQueryTab) nextQuery.tab = targetQueryTab
  else delete nextQuery.tab
  void router.replace({ query: nextQuery })
})

const handleNotice = ref('')
const handleDialogOpen = ref(false)
const nextHandle = ref('')
const nextHandleTouched = ref(false)
const handleSubmitting = ref(false)
const handleFailure = ref<MessageKey | ''>('')
const handleRetryCommand = shallowRef<AdminHandleCommand | null>(null)
let handleRequest: AbortController | undefined

const trimmedNextHandle = computed(() => nextHandle.value.trim())
const nextHandleValid = computed(() => validAdminHandle(trimmedNextHandle.value))
const nextHandleChanged = computed(() => trimmedNextHandle.value !== props.session.handle)
const nextHandleInvalid = computed(() =>
  nextHandleTouched.value && trimmedNextHandle.value.length > 0 && (!nextHandleValid.value || !nextHandleChanged.value))
const canSubmitHandle = computed(() =>
  !handleSubmitting.value && nextHandleValid.value && nextHandleChanged.value)

function resetHandleForm(handle = '', open = false) {
  handleDialogOpen.value = open
  nextHandle.value = handle
  nextHandleTouched.value = false
  handleFailure.value = ''
  handleRetryCommand.value = null
}

function openHandleRename() {
  if (props.busy || handleSubmitting.value) return
  handleNotice.value = ''
  resetHandleForm(props.session.handle, true)
}

function closeHandleRename(force = false) {
  if (handleSubmitting.value && !force) return
  handleRequest?.abort()
  handleRequest = undefined
  resetHandleForm()
  handleSubmitting.value = false
}

function onHandleInput() {
  handleFailure.value = ''
  handleRetryCommand.value = null
}

async function submitHandleRename() {
  if (handleSubmitting.value || props.sessionSignal.aborted) return
  const activeSession = props.session
  nextHandleTouched.value = true
  const candidate = trimmedNextHandle.value
  if (!validAdminHandle(candidate) || candidate === activeSession.handle) return

  const pending = handleRetryCommand.value
  const command: AdminHandleCommand = pending ?? {
    expectedHandle: activeSession.handle,
    newHandle: candidate,
    idempotencyKey: crypto.randomUUID(),
  }

  handleRequest?.abort()
  const current = handleRequest = new AbortController()
  const signal = AbortSignal.any([current.signal, props.sessionSignal, lifetime.signal])
  handleSubmitting.value = true
  handleFailure.value = ''
  let submitted = Boolean(pending)
  try {
    const proof = pending ? undefined : await requestAdminHandleProof(command, signal)
    signal.throwIfAborted()
    submitted = true
    const receipt = await executeAdminHandleRename(activeSession, command, proof, signal)
    if (signal.aborted) return
    emit('handle-updated', receipt.handle)
    closeHandleRename(true)
    handleNotice.value = receipt.handle
    void refreshSession(lifetime.signal, false).catch(() => {})
  } catch (cause) {
    if (signal.aborted) return
    if (cause instanceof ApiError && cause.status === 401) {
      closeHandleRename(true)
      emit('session-lost', cause)
    } else if (cause instanceof ApiError && cause.status === 409) {
      handleRetryCommand.value = null
      handleFailure.value = 'admin.renameHandleConflict'
      emit('revalidate')
    } else if (cause instanceof ApiError && cause.status === 428) {
      handleRetryCommand.value = null
      handleFailure.value = 'admin.renameHandleProofRequired'
    } else if (submitted && (!(cause instanceof ApiError) || cause.status >= 500)) {
      handleRetryCommand.value = command
      handleFailure.value = 'admin.renameHandleUnconfirmed'
    } else if (cause instanceof DOMException && cause.name === 'NotAllowedError') {
      handleFailure.value = 'admin.renameHandleCanceled'
    } else {
      handleFailure.value = 'admin.renameHandleFailed'
    }
  } finally {
    if (handleRequest === current) handleRequest = undefined
    handleSubmitting.value = false
  }
}

onUnmounted(() => {
  closeHandleRename(true)
  lifetime.abort()
})

const nativeInputAttrs = {
  handle: { id: 'admin-handle-rename-input' },
} satisfies Record<string, InputHTMLAttributes>
</script>

<template>
  <FsusTabs v-model="selected" class="admin-account-tabs">
    <FsusTabPane name="overview" :label="t('admin.identityTab.overview')">
      <div v-if="visited.overview" class="admin-account-stack">
        <FsusSettingsSection
          :title="t('admin.session')"
          :description="t('admin.sessionSummary')"
          v-bind="({ 'data-fsus-density': 'compact' }) as HTMLAttributes"
        >
          <template #actions>
            <FsusInlineActions class="admin-session-actions" v-bind="({ 'data-fsus-density': 'compact' }) as HTMLAttributes">
              <FsusTag size="sm" tone="success">{{ t('admin.sessionActive') }}</FsusTag>
              <FsusButton v-if="canUsePasskeys" variant="ghost" :disabled="busy" @click="openHandleRename">{{ t('admin.renameHandle') }}</FsusButton>
            </FsusInlineActions>
          </template>
          <FsusAlert v-if="handleNotice" :title="t('admin.renameHandleSuccess', { handle: handleNotice })" tone="success" :closable="false" show-icon />
          <FsusKeyValueGrid v-bind="({ 'data-fsus-density': 'compact' }) as HTMLAttributes">
            <FsusKeyValueItem :label="t('admin.handle')"><code>{{ session.handle }}</code></FsusKeyValueItem>
            <FsusKeyValueItem :label="t('admin.sessionGeneration')"><code>{{ session.generation.toString() }}</code></FsusKeyValueItem>
            <FsusKeyValueItem :label="t('admin.expires')">
              <time :datetime="new Date(session.expiresAt).toISOString()">{{ new Date(session.expiresAt).toLocaleString(siteLocale) }}</time>
            </FsusKeyValueItem>
          </FsusKeyValueGrid>
        </FsusSettingsSection>

        <SiteDisplayName />
        <SiteSessions />
        <AdminSessionHistory :session="session" :session-signal="sessionSignal" @session-lost="emit('session-lost', $event)" />
      </div>
    </FsusTabPane>

    <FsusTabPane name="credentials" :label="t('admin.identityTab.credentials')">
      <div v-if="visited.credentials" class="admin-account-stack">
        <SitePasskeys />
        <SiteMfaSection />
        <SitePqDeviceKeys />
        <SiteRecoveryKey />
      </div>
    </FsusTabPane>

    <FsusTabPane name="comments" :label="t('page.own-comments')">
      <OwnComments v-if="visited.comments" embedded />
    </FsusTabPane>

    <FsusTabPane name="messages" :label="t('admin.identityTab.messages')">
      <Messages v-if="visited.messages" embedded />
    </FsusTabPane>
  </FsusTabs>

  <FsusDialog :open="handleDialogOpen" :title="t('admin.renameHandleDialogTitle')"
    width="min(30rem, calc(100vw - 2rem))" :close-on-escape="!handleSubmitting" :close-on-click-backdrop="!handleSubmitting"
    :show-close="!handleSubmitting" @update:open="open => { if (!open) closeHandleRename() }">
    <form id="admin-handle-rename-form" class="admin-handle-dialog-body" @submit.prevent="submitHandleRename">
      <FsusAlert v-if="handleFailure" :title="t(handleFailure)" tone="danger" :closable="false" show-icon />
      <p class="admin-handle-desc">{{ t('admin.renameHandlePasskeyNote') }}</p>
      <div class="admin-handle-field">
        <label for="admin-handle-rename-input">{{ t('admin.renameHandleLabel') }}</label>
        <FsusInput :model-value="nextHandle" @update:model-value="value => nextHandle = String(value)" :disabled="handleSubmitting" :placeholder="session.handle"
          v-bind="{ ...nativeInputAttrs.handle, ...({ maxlength: WireLimits.AdminHandleBytes, autocorrect: 'off', autocapitalize: 'none', spellcheck: 'false', 'aria-describedby': 'admin-handle-rename-hint', 'aria-invalid': nextHandleInvalid ? 'true' : undefined }) }"
          @input="onHandleInput" @blur="nextHandleTouched = true" />
        <p id="admin-handle-rename-hint" :class="nextHandleInvalid ? 'admin-handle-validation' : 'admin-handle-hint'">
          {{ t(nextHandleInvalid && !nextHandleValid ? 'admin.renameHandleInvalid' : 'admin.renameHandleHint') }}
        </p>
      </div>
    </form>
    <template #footer>
      <FsusInlineActions v-bind="({ 'data-fsus-density': 'compact' }) as HTMLAttributes">
        <FsusButton :disabled="handleSubmitting" @click="closeHandleRename()">{{ t('nav.cancel') }}</FsusButton>
        <FsusButton native-type="submit" variant="primary" v-bind="{ form: 'admin-handle-rename-form' }" :loading="handleSubmitting" :disabled="!canSubmitHandle">
          {{ t(handleRetryCommand ? 'admin.renameHandleRetry' : 'admin.renameHandleConfirm') }}
        </FsusButton>
      </FsusInlineActions>
    </template>
  </FsusDialog>
</template>

<style scoped lang="scss">
@use '../admin-surface' as surface;

.admin-account-tabs { min-inline-size: 0; }
.admin-account-stack { display: grid; gap: var(--fsus-space-4); min-inline-size: 0; }
.admin-session-actions { align-items: center; }
.admin-handle-dialog-body { display: grid; gap: var(--fsus-space-3); }
.admin-handle-desc { margin: 0; color: var(--fsus-color-text-quiet); font-size: var(--fsus-typography-caption-md-size); line-height: 1.55; }
.admin-handle-field { @include surface.field-stack; }
.admin-handle-field label { @include surface.field-label; }
.admin-handle-hint { @include surface.field-hint; }
.admin-handle-validation { @include surface.field-error; }
</style>
