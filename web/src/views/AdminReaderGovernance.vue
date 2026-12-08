<script setup lang="ts">
import type { InputHTMLAttributes } from 'vue'
import type { HTMLAttributes } from 'vue'
import { computed, onMounted, ref, shallowRef, watch } from 'vue'
import {
  FsusInput, FsusAlert, FsusButton, FsusDialog, FsusEmptyState, FsusInlineActions,
  FsusResourceList, FsusResourceListItem, FsusSegmentedControl, FsusSkeleton, FsusTag, type FsusSegmentOption,
} from '@ozwasyd/fsusui'
import { ApiError } from '../../contracts/aeds'
import type { AdminSession } from '../../contracts/admin-identity'
import {
  executeReaderStatusChange, readAdminReaderAccounts, requestReaderStatusProof, validReaderGovernanceReason,
  type AdminReaderAccount, type AdminReaderAccountPage, type AdminReaderStatusCommand, type AdminReaderStatusFilter,
} from '../../contracts/admin-readers'
import { WireLimits } from '../../contracts/wire.generated'
import { t, type MessageKey } from '../siteLocale'
import { useDelayedBusy } from '../delayedBusy'
import { isAdminSessionLost, useAdminRequests } from './adminSessionClear'

type LoadSource = 'initial' | 'search' | 'filter' | 'refresh' | 'more' | 'after-mutation'

const props = defineProps<{ session: AdminSession; sessionSignal: AbortSignal }>()
const emit = defineEmits<{ 'session-lost': [error: ApiError] }>()

const page = shallowRef<AdminReaderAccountPage | null>(null)
const items = shallowRef<AdminReaderAccount[]>([])
const keyword = ref('')
const appliedKeyword = ref('')
const statusFilter = ref<AdminReaderStatusFilter>('all')
const loading = ref(false)
const loadingSource = ref<LoadSource | null>(null)
const submitting = ref(false)
const failure = ref<MessageKey | ''>('')
const notice = ref<MessageKey | ''>('')
const noticeParams = shallowRef<Record<string, string | number>>({})

const target = shallowRef<AdminReaderAccount | null>(null)
const targetEnabled = ref(false)
const reason = ref('')
const reasonTouched = ref(false)
const dialogFailure = ref<MessageKey | ''>('')
const retryCommand = shallowRef<AdminReaderStatusCommand | null>(null)

const busy = computed(() => loading.value || submitting.value)
const searchLoading = useDelayedBusy(() => loading.value && loadingSource.value === 'search')
const refreshLoading = useDelayedBusy(() => loading.value && loadingSource.value === 'refresh')
const moreLoading = useDelayedBusy(() => loading.value && loadingSource.value === 'more')
const reasonValid = computed(() => validReaderGovernanceReason(reason.value))
const reasonInvalid = computed(() => reasonTouched.value && !reasonValid.value)

function clearState() {
  page.value = null
  items.value = []
  loading.value = false
  loadingSource.value = null
  submitting.value = false
  failure.value = ''
  notice.value = ''
  noticeParams.value = {}
  closeDialog(true)
}

const requests = useAdminRequests(() => [props.session, props.sessionSignal] as const, clearState)

function closeDialog(force = false) {
  if (submitting.value && !force) return
  target.value = null
  reason.value = ''
  reasonTouched.value = false
  dialogFailure.value = ''
  retryCommand.value = null
}

function openAction(account: AdminReaderAccount, nextEnabled: boolean) {
  if (submitting.value) return
  closeDialog(true)
  target.value = account
  targetEnabled.value = nextEnabled
}

function onReasonInput() {
  dialogFailure.value = ''
  retryCommand.value = null
}

async function load(append = false, source: LoadSource = append ? 'more' : 'refresh') {
  if (props.sessionSignal.aborted || submitting.value) return
  const req = requests.start()
  loading.value = true
  loadingSource.value = source
  failure.value = ''
  if (!append) notice.value = ''
  try {
    const after = append && page.value?.hasMore
      ? { accountId: page.value.nextCursorAccountId, userId: page.value.nextCursorUserId }
      : undefined
    const next = await readAdminReaderAccounts(props.session, {
      status: statusFilter.value, keyword: appliedKeyword.value, after,
    }, req.signal)
    if (req.signal.aborted) return
    page.value = next
    items.value = append ? [...items.value, ...next.items] : [...next.items]
  } catch (cause) {
    if (req.signal.aborted) return
    if (isAdminSessionLost(cause)) emit('session-lost', cause)
    else failure.value = 'admin.readers.loadFailed'
  } finally {
    if (req.finish()) {
      loading.value = false
      loadingSource.value = null
    }
  }
}

function submitSearch() {
  appliedKeyword.value = keyword.value.trim()
  void load(false, 'search')
}

function clearSearch() {
  keyword.value = ''
  appliedKeyword.value = ''
  statusFilter.value = 'all'
  void load(false, 'filter')
}

function selectStatus(value: string | number | boolean | undefined) {
  if (submitting.value) return
  if (value !== 'all' && value !== 'enabled' && value !== 'disabled') return
  if (statusFilter.value === value) return
  statusFilter.value = value
  void load(false, 'filter')
}
const statusFilterOptions = computed<FsusSegmentOption[]>(() => [
  { value: 'all', label: page.value ? t('admin.readers.filterAllCount', { count: page.value.enabledTotal + page.value.disabledTotal }) : t('account.message129') },
  { value: 'enabled', label: page.value ? t('admin.readers.filterEnabledCount', { count: page.value.enabledTotal }) : t('admin.readers.filterEnabled') },
  { value: 'disabled', label: page.value ? t('admin.readers.filterDisabledCount', { count: page.value.disabledTotal }) : t('admin.readers.filterDisabled') },
])

async function submitGovernance() {
  const account = target.value
  if (!account || submitting.value || props.sessionSignal.aborted) return
  reasonTouched.value = true
  const trimmedReason = reason.value.trim()
  if (!validReaderGovernanceReason(trimmedReason)) return

  const pending = retryCommand.value
  const command: AdminReaderStatusCommand = pending ?? {
    userId: account.userId,
    expectedGeneration: account.generation,
    targetEnabled: targetEnabled.value,
    idempotencyKey: crypto.randomUUID(),
    reason: trimmedReason,
  }

  loading.value = false
  loadingSource.value = null
  const req = requests.start()
  submitting.value = true
  dialogFailure.value = ''
  let submitted = Boolean(pending)
  try {
    const proof = pending ? undefined : await requestReaderStatusProof(command, req.signal)
    req.signal.throwIfAborted()
    submitted = true
    const receipt = await executeReaderStatusChange(props.session, command, proof, req.signal)
    if (req.signal.aborted) return
    const label = accountLabel(account)
    closeDialog(true)
    noticeParams.value = { account: label, sessions: receipt.revokedSessionCount }
    notice.value = receipt.enabled ? 'admin.readers.enabledNotice' : 'admin.readers.disabledNotice'
    submitting.value = false
    await load(false, 'after-mutation')
  } catch (cause) {
    if (req.signal.aborted) return
    if (isAdminSessionLost(cause)) {
      closeDialog(true)
      emit('session-lost', cause)
    } else if (cause instanceof ApiError && cause.status === 409) {
      retryCommand.value = null
      dialogFailure.value = 'admin.readers.conflict'
      submitting.value = false
      await load(false, 'after-mutation')
    } else if (cause instanceof ApiError && cause.status === 428) {
      retryCommand.value = null
      dialogFailure.value = 'admin.readers.proofRequired'
    } else if (submitted && (!(cause instanceof ApiError) || cause.status>= 500)) {
      retryCommand.value = command
      dialogFailure.value = 'admin.readers.unconfirmed'
    } else if (cause instanceof DOMException && cause.name === 'NotAllowedError') {
      dialogFailure.value = 'admin.readers.passkeyCanceled'
    } else {
      dialogFailure.value = 'admin.readers.actionFailed'
    }
  } finally {
    req.finish()
    submitting.value = false
  }
}

function accountLabel(item: AdminReaderAccount): string {
  return item.displayName || item.name
}

function formatTime(unixMs: bigint): string {
  return new Date(Number(unixMs)).toLocaleString()
}

function securitySummary(item: AdminReaderAccount): string {
  const parts = [
    item.passkeyCount> 0
      ? t('admin.readers.passkeyCount', { count: item.passkeyCount })
      : t('admin.readers.noPasskey'),
    t('admin.readers.activeSessions', { count: item.activeSessionCount }),
    t('admin.readers.comments', { count: item.commentCount }),
  ]
  if (item.hasRecoveryKey) parts.push(t('admin.readers.recoveryConfigured'))
  if (item.hasTotp) parts.push(t('admin.readers.totpConfigured'))
  return parts.join(' · ')
}

watch(() => props.sessionSignal, signal => {
  if (!signal.aborted && page.value === null && !loading.value) void load(false, 'initial')
})
onMounted(() => {
  if (!props.sessionSignal.aborted && page.value === null) void load(false, 'initial')
})
const nativeInputAttrs = {
  keyword: { id: 'admin-readers-keyword' },
  reason: { id: 'admin-reader-governance-reason' },
} satisfies Record<string, InputHTMLAttributes>

</script>

<template>
  <section class="admin-readers" aria-labelledby="admin-readers-heading" :aria-busy="busy">
    <h2 id="admin-readers-heading" class="readers-sr-title">{{ t('admin.readers.heading') }}</h2>

    <div class="readers-toolbar">
      <div class="readers-search-region" role="search">
        <form class="readers-search-form" @submit.prevent="submitSearch">
          <label for="admin-readers-keyword">{{ t('admin.readers.searchLabel') }}</label>
          <FsusInput type="search" :model-value="keyword" @update:model-value="value => keyword = String(value)" :placeholder="t('admin.readers.searchPlaceholder')" :disabled="submitting"
            v-bind="{ ...nativeInputAttrs.keyword, ...({ maxlength: WireLimits.AdminReaderKeywordChars, autocorrect: 'off', autocapitalize: 'none', spellcheck: 'false', enterkeyhint: 'search' }) }" clearable />
          <FsusButton native-type="submit" :disabled="submitting" :loading="searchLoading">{{ t('page.search') }}</FsusButton>
        </form>
      </div>
      <div class="readers-filter-row">
        <div class="readers-status-group">
          <FsusSegmentedControl
            :model-value="statusFilter"
            :options="statusFilterOptions"
            v-bind="({ 'aria-label': t('admin.readers.statusFilter') }) as HTMLAttributes"
            @update:model-value="selectStatus"
          />
        </div>
        <FsusInlineActions>
          <FsusButton v-if="appliedKeyword || statusFilter !== 'all'" variant="ghost" :disabled="submitting" @click="clearSearch">{{ t('admin.readers.resetFilters') }}</FsusButton>
          <FsusButton variant="ghost" :loading="refreshLoading" :disabled="submitting" @click="load(false, 'refresh')">{{ t('account.inboxRefresh') }}</FsusButton>
        </FsusInlineActions>
      </div>
    </div>

    <FsusAlert v-if="failure" :title="t(failure)" tone="danger" :closable="false" show-icon />
    <FsusAlert v-if="notice" :title="t(notice, noticeParams)" tone="success" :closable="false" show-icon />
    <FsusSkeleton v-if="loading && page === null" :rows="4" animated />

    <template v-else-if="page">
      <p class="readers-summary" role="status">{{ t('admin.readers.countSummary', { count: page.total }) }}</p>
      <FsusEmptyState v-if="items.length === 0" :title="t(appliedKeyword || statusFilter !== 'all' ? 'admin.readers.emptyFiltered' : 'admin.readers.empty')" role="status" />
      <FsusResourceList v-else class="readers-list" v-bind="({ 'data-fsus-density': 'compact' }) as HTMLAttributes">
        <FsusResourceListItem v-for="item in items" :key="item.userId" :title="accountLabel(item)">

            <div class="readers-item-tags">
              <FsusTag size="sm" :tone="item.enabled ? 'success' : 'danger'">{{ t(item.enabled ? 'admin.readers.filterEnabled' : 'admin.readers.filterDisabled') }}</FsusTag>
              <span v-if="item.accountId> 0" class="readers-mono">#{{ item.accountId }}</span>
              <span v-if="item.displayName && item.displayName !== item.name" class="readers-mono">{{ item.name }}</span>
              <span>{{ t('admin.readers.generation', { generation: item.generation.toString() }) }}</span>
            </div>
            <p class="readers-meta-line">{{ securitySummary(item) }}</p>
            <p v-if="item.registeredAtUnixMs> 0n || item.lastUsedAtUnixMs> 0n" class="readers-meta-line">
              <template v-if="item.registeredAtUnixMs> 0n">
                {{ t('admin.readers.registeredAt') }}
                <time :datetime="new Date(Number(item.registeredAtUnixMs)).toISOString()">{{ formatTime(item.registeredAtUnixMs) }}</time>
              </template>
              <template v-if="item.registeredAtUnixMs> 0n && item.lastUsedAtUnixMs> 0n"> · </template>
              <template v-if="item.lastUsedAtUnixMs> 0n">
                {{ t('admin.readers.lastUsedAt') }}
                <time :datetime="new Date(Number(item.lastUsedAtUnixMs)).toISOString()">{{ formatTime(item.lastUsedAtUnixMs) }}</time>
              </template>
            </p>
            <p v-if="item.lastGovernanceAtUnixMs> 0n" class="readers-meta-line readers-audit-line">
              {{ t('admin.readers.lastGovernance', { actor: item.lastGovernanceActor, time: formatTime(item.lastGovernanceAtUnixMs), reason: item.lastGovernanceReason }) }}
            </p>

          <template #actions>
            <FsusButton v-if="item.enabled" variant="ghost" tone="danger" :disabled="submitting" @click="openAction(item, false)">{{ t('admin.readers.disableAction') }}</FsusButton>
            <FsusButton v-else variant="ghost" :disabled="submitting" @click="openAction(item, true)">{{ t('admin.readers.enableAction') }}</FsusButton>
          </template>
        </FsusResourceListItem>
      </FsusResourceList>

      <div v-if="page.hasMore" class="readers-more">
        <FsusButton variant="ghost" :loading="moreLoading" :disabled="submitting" @click="load(true, 'more')">{{ t('admin.readers.loadMore') }}</FsusButton>
      </div>
    </template>

    <FsusDialog :open="target !== null" :title="t(targetEnabled ? 'admin.readers.enableDialogTitle' : 'admin.readers.disableDialogTitle')"
      width="min(30rem, calc(100vw - 2rem))" :close-on-escape="!submitting" :close-on-click-backdrop="!submitting"
      :show-close="!submitting" @update:open="open => { if (!open) closeDialog() }">
      <form v-if="target" id="admin-reader-governance-form" class="readers-dialog-body" @submit.prevent="submitGovernance">
        <FsusAlert v-if="dialogFailure" :title="t(dialogFailure)" tone="danger" :closable="false" show-icon />
        <p class="readers-dialog-target">
          <strong>{{ accountLabel(target) }}</strong>
          <span v-if="target.accountId> 0" class="readers-mono"> #{{ target.accountId }}</span>
        </p>
        <p class="readers-dialog-desc">{{ t(targetEnabled ? 'admin.readers.enableConsequence' : 'admin.readers.disableConsequence', { sessions: target.activeSessionCount }) }}</p>
        <div class="readers-field">
          <label for="admin-reader-governance-reason">{{ t('admin.readers.reasonLabel') }}</label>
          <FsusInput type="textarea" :model-value="reason" @update:model-value="value => reason = String(value)" :disabled="submitting" :placeholder="t('admin.readers.reasonPlaceholder')"
            v-bind="{ ...nativeInputAttrs.reason, ...({ maxlength: WireLimits.AdminReaderReasonChars, 'aria-describedby': 'admin-reader-governance-reason-hint', 'aria-invalid': reasonInvalid ? 'true' : undefined }) }"
            @input="onReasonInput" @blur="reasonTouched = true" />
          <p id="admin-reader-governance-reason-hint" :class="reasonInvalid ? 'readers-validation' : 'readers-hint'">{{ t('admin.readers.reasonHint') }}</p>
        </div>
      </form>
      <template #footer>
        <FsusInlineActions>
          <FsusButton :disabled="submitting" @click="closeDialog()">{{ t('nav.cancel') }}</FsusButton>
          <FsusButton native-type="submit" v-bind="{ form: 'admin-reader-governance-form' }" :variant="targetEnabled ? 'primary' : 'danger'" :loading="submitting" :disabled="submitting">
            {{ retryCommand ? t('admin.readers.retryConfirm') : t(targetEnabled ? 'admin.readers.confirmEnable' : 'admin.readers.confirmDisable') }}
          </FsusButton>
        </FsusInlineActions>
      </template>
    </FsusDialog>
  </section>
</template>

<style scoped lang="scss">
@use '../admin-collection' as collection;
@use '../shared-fields' as fields;
.admin-readers { display: grid; gap: var(--fsus-space-3); min-width: 0; }
.readers-sr-title { @include collection.sr-title; }
.readers-toolbar { display: grid; gap: var(--fsus-space-3); }
.readers-search-region { display: block; }
.readers-search-form { display: grid; grid-template-columns: auto minmax(12rem, 28rem) auto; align-items: center; justify-content: start; gap: var(--fsus-space-3); }
.readers-search-form label, .readers-field label { @include fields.admin-label; }
.readers-filter-row { @include collection.toolbar; }
.readers-status-group { max-inline-size: 100%; overflow-x: auto; white-space: nowrap; }
.readers-summary { margin: 0; color: var(--fsus-color-text-quiet); font-size: var(--fsus-typography-caption-md-size); }
.readers-item-tags { display: flex; flex-wrap: wrap; align-items: center; gap: var(--fsus-space-2); margin-block-end: var(--fsus-space-1); }
.readers-mono { font-family: var(--fsus-typography-family-monospace, ui-monospace, SFMono-Regular, Menlo, monospace); font-size: var(--fsus-typography-caption-md-size); color: var(--fsus-color-text-quiet); overflow-wrap: anywhere; }
.readers-meta-line { margin: var(--fsus-space-1) 0 0; color: var(--fsus-color-text-quiet); font-size: var(--fsus-typography-caption-md-size); line-height: 1.5; overflow-wrap: anywhere; }
.readers-audit-line { color: var(--fsus-color-text-primary); }
.readers-more { display: flex; justify-content: flex-start; }
.readers-dialog-body { display: grid; gap: var(--fsus-space-3); }
.readers-dialog-target, .readers-dialog-desc { margin: 0; line-height: 1.55; overflow-wrap: anywhere; }
.readers-dialog-desc { color: var(--fsus-color-text-quiet); font-size: var(--fsus-typography-caption-md-size); }
.readers-field { display: grid; gap: var(--fsus-space-1); }
.readers-hint, .readers-validation { margin: 0; font-size: var(--fsus-typography-caption-md-size); }
.readers-hint { color: var(--fsus-color-text-quiet); }
.readers-validation { color: var(--fsus-status-danger); }
@media (max-width: 40rem) {
  .readers-search-form { grid-template-columns: minmax(0, 1fr) auto; }
  .readers-search-form label { grid-column: 1 / -1; }
}
</style>
