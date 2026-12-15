<script setup lang="ts">
import { t, type MessageKey } from '../siteLocale'
import { computed, onMounted, onScopeDispose, ref, shallowRef, watch, type InputHTMLAttributes } from 'vue'
import { RouterLink } from 'vue-router'
import {
  FsusAlert, FsusButton, FsusCheckbox, FsusDialog, FsusEmptyState, FsusInlineActions, FsusInput,
  FsusSkeleton, FsusTable, FsusTag, type FsusTableColumnDef,
} from '@ozwasyd/fsusui'
import { ApiError } from '../../contracts/aeds'
import { adminDeleteArticle } from '../../contracts/admin-identity'
import { isValidAdminArticleRollbackReason } from '../../contracts/admin-article-rollback'
import { ArticleTrashPurgeDisposition, executeTrashPublication, executeTrashPurge, executeTrashRestore,
  readTrashPublication, readTrashPublicationAvailability, readTrashPurgeAvailability, readTrashPurgePreview,
  readTrashRestoreAvailability, requestTrashPublicationProof, requestTrashPurgeProof, requestTrashRestoreProof } from '../../contracts/admin-article-trash'
import { listAdminArticles, type AuthorArticlePage, type AuthorArticleQuery, type AuthorArticleRow } from '../../contracts/author-articles'
import type { AdminArticleTrashPublicationIntent, AdminArticleTrashPublicationPreview, AdminArticleTrashPurgeIntent, AdminArticleTrashPurgePreview, AdminArticleTrashRestoreIntent } from '../../contracts/wire-records-admin.generated'
import { useDelayedBusy } from '../delayedBusy'

const props = withDefaults(defineProps<{
  sessionSignal: AbortSignal
  trash?: boolean
  active?: boolean
  keyword?: string
  taxonomyFilter?: { kind: 'category' | 'tag'; id: number; name: string }
}>(), { trash: false, active: true, keyword: '', taxonomyFilter: undefined })
const emit = defineEmits<{
  'session-lost': [cause: ApiError]
  busy: [value: boolean]
  'update:keyword': [value: string]
  'clear-taxonomy-filter': []
}>()
const lifetime = new AbortController()
const signal = AbortSignal.any([lifetime.signal, props.sessionSignal])
const page = shallowRef<AuthorArticlePage>()
const query = shallowRef<AuthorArticleQuery>({ trash: props.trash })
const keyword = computed({ get: () => props.keyword, set: value => emit('update:keyword', value) })
const reading = ref(false)
const failed = ref(false)
const restoreAvailable = ref(false)
const publicationAvailable = ref(false)
const purgeAvailable = ref(false)
const publication = shallowRef<AdminArticleTrashPublicationPreview>()
const reason = ref('')
const selected = shallowRef<AuthorArticleRow>()
const retry = shallowRef<AdminArticleTrashRestoreIntent | AdminArticleTrashPublicationIntent>()
const restoring = ref(false)
const restoreFailure = ref<MessageKey | ''>('')
const purgeTarget = shallowRef<AuthorArticleRow>()
const purgePreview = shallowRef<AdminArticleTrashPurgePreview>()
const purgePreviewLoading = ref(false)
const purgePreviewFailed = ref(false)
const purgeConfirmed = ref(false)
const purging = ref(false)
const purgeRetry = shallowRef<AdminArticleTrashPurgeIntent>()
const purgeFailure = ref<MessageKey | ''>('')
const deleteTarget = shallowRef<AuthorArticleRow>()
const deleting = ref(false)
const deleteFailure = ref<MessageKey | ''>('')
const notice = ref<MessageKey | ''>('')
const noticeParams = shallowRef<Record<string, string | number>>({})
const stateLabels: Record<AuthorArticleRow['state'], MessageKey> = {
  draft: 'admin.inventory.stateDraft', scheduled: 'admin.inventory.stateScheduled',
  published: 'admin.inventory.statePublished', retracted: 'admin.inventory.stateRetracted', deleted: 'admin.inventory.stateDeleted',
}
const stateTagTypes: Record<AuthorArticleRow['state'], 'info' | 'warning' | 'success' | 'danger'> = {
  draft: 'info', scheduled: 'warning', published: 'success', retracted: 'warning', deleted: 'danger',
}
const mutating = computed(() => restoring.value || purging.value || deleting.value || !!retry.value || !!purgeRetry.value)
const busy = computed(() => reading.value || mutating.value)
const readSource = ref<'initial' | 'search' | 'page' | 'after-mutation' | null>(null)
const searchLoading = useDelayedBusy(() => reading.value && readSource.value === 'search')
let readRequest: AbortController | undefined
const headingId = `admin-article-inventory-${props.trash ? 'trash' : 'active'}`
const keywordId = `${headingId}-keyword`
const keywordAttrs = { id: keywordId } satisfies InputHTMLAttributes
const publicationReasonAttrs = { id: 'admin-trash-publication-reason' } satisfies InputHTMLAttributes
const rows = computed(() => [...page.value?.items ?? []])
const columns = computed<FsusTableColumnDef[]>(() => [
  { key: 'title', prop: 'title', label: t('admin.articles.title'), minWidth: 240 },
  ...(!query.value.trash || restoreAvailable.value || publicationAvailable.value || purgeAvailable.value
    ? [{ key: 'actions', label: t('admin.articles.actions'), minWidth: query.value.trash ? 220 : 180 }] : []),
])
watch(() => busy.value || !!selected.value || !!purgeTarget.value || !!deleteTarget.value, value => emit('busy', value), { immediate: true, flush: 'sync' })
watch(() => props.active, active => { if (active) void search(query.value.trash, 'initial') })
watch(() => props.taxonomyFilter, () => { if (props.active) void search(query.value.trash, 'initial') })
onScopeDispose(() => {
  readRequest?.abort()
  lifetime.abort()
})

onMounted(() => {
  if (props.active) void search(query.value.trash, 'initial')
  if (props.trash) {
    for (const [available, read] of [
      [restoreAvailable, readTrashRestoreAvailability],
      [publicationAvailable, readTrashPublicationAvailability],
      [purgeAvailable, readTrashPurgeAvailability],
    ] as const) {
      void read(signal).then(value => { if (!signal.aborted) available.value = value }).catch(sessionError)
    }
  }
})

watch(selected, async (row, _, onCleanup) => {
  publication.value = undefined
  reason.value = ''
  if (!row || !publicationAvailable.value) return
  const request = new AbortController()
  onCleanup(() => request.abort())
  try {
    const former = await readTrashPublication(row.id, row.revision, AbortSignal.any([signal, request.signal]))
    if (!signal.aborted && !request.signal.aborted && selected.value === row) publication.value = former
  } catch (cause) {
    if (!request.signal.aborted) sessionError(cause)
  }
}, { flush: 'sync' })

watch(purgeTarget, async (row, _, onCleanup) => {
  purgePreview.value = undefined
  purgePreviewFailed.value = false
  purgeConfirmed.value = false
  if (!row || !purgeAvailable.value) {
    purgePreviewLoading.value = false
    return
  }
  const request = new AbortController()
  onCleanup(() => request.abort())
  purgePreviewLoading.value = true
  try {
    const preview = await readTrashPurgePreview(row.id, row.revision, AbortSignal.any([signal, request.signal]))
    if (!signal.aborted && !request.signal.aborted && purgeTarget.value === row) purgePreview.value = preview
  } catch (cause) {
    if (!request.signal.aborted && !signal.aborted && purgeTarget.value === row) {
      if (cause instanceof ApiError && cause.status === 401) {
        purgeTarget.value = undefined
        emit('session-lost', cause)
      } else {
        purgePreviewFailed.value = true
      }
    }
  } finally {
    if (!request.signal.aborted && purgeTarget.value === row) purgePreviewLoading.value = false
  }
}, { flush: 'sync' })

function sessionError(cause: unknown) {
  if (!signal.aborted && cause instanceof ApiError && cause.status === 401) emit('session-lost', cause)
}

async function load(next: AuthorArticleQuery, source: 'initial' | 'search' | 'page' | 'after-mutation' = 'page') {
  if (mutating.value || signal.aborted) return
  readRequest?.abort()
  const current = readRequest = new AbortController()
  const requestSignal = AbortSignal.any([signal, current.signal])
  reading.value = true
  readSource.value = source
  failed.value = false
  query.value = next
  try {
    const result = await listAdminArticles(next, requestSignal)
    if (!requestSignal.aborted) page.value = result
  } catch (cause) {
    if (requestSignal.aborted) return
    page.value = undefined
    if (cause instanceof ApiError && cause.status === 401) emit('session-lost', cause)
    else failed.value = true
  } finally {
    if (readRequest === current) {
      readRequest = undefined
      reading.value = false
      readSource.value = null
    }
  }
}

function search(trash = query.value.trash, source: 'initial' | 'search' = 'search') {
  return load({
    trash,
    keyword: keyword.value.trim(),
    match: 'title-summary',
    ...(props.taxonomyFilter?.kind === 'category' ? { categoryId: props.taxonomyFilter.id } : {}),
    ...(props.taxonomyFilter?.kind === 'tag' ? { tagId: props.taxonomyFilter.id } : {}),
  }, source)
}

function nextPage() {
  if (page.value?.nextId) return load({ ...query.value, beforeId: page.value.nextId }, 'page')
}

async function restore(publicly = false) {
  const pending = retry.value
  const row = selected.value
  const former = publication.value
  if (restoring.value || reading.value || signal.aborted || (!pending && !row)) return
  if (!pending && (publicly ? !former || !isValidAdminArticleRollbackReason(reason.value.trim()) : !restoreAvailable.value)) return
  const intent = pending ?? {
    articleId: row!.id, expectedRevision: row!.revision, idempotencyKey: crypto.randomUUID(),
    ...(publicly && former ? { sourceRevision: former.sourceRevision, sourcePublicationId: former.sourcePublicationId, reason: reason.value.trim() } : {}),
  }
  const publicIntent = 'sourcePublicationId' in intent ? intent as AdminArticleTrashPublicationIntent : undefined
  restoreFailure.value = ''
  notice.value = ''
  restoring.value = true
  let submitted = !!pending
  let refresh = false
  try {
    const proof = pending ? undefined : publicIntent
      ? await requestTrashPublicationProof(publicIntent, signal) : await requestTrashRestoreProof(intent, signal)
    signal.throwIfAborted()
    submitted = true
    const receipt = publicIntent ? await executeTrashPublication(publicIntent, proof, signal) : await executeTrashRestore(intent, proof, signal)
    if (signal.aborted) return
    retry.value = undefined
    selected.value = undefined
    noticeParams.value = { article: receipt.articleId, revision: String(receipt.revision) }
    notice.value = publicIntent ? 'admin.inventory.republished' : 'admin.inventory.restored'
    refresh = true
  } catch (cause) {
    if (signal.aborted) return
    if (cause instanceof ApiError && cause.status === 401) {
      emit('session-lost', cause)
    } else if (submitted && (!(cause instanceof ApiError) || cause.status >= 500)) {
      selected.value = undefined
      retry.value = intent
      restoreFailure.value = 'admin.inventory.unknown'
    } else {
      retry.value = undefined
      selected.value = undefined
      restoreFailure.value = 'admin.inventory.restoreFailed'
      refresh = true
    }
  } finally { restoring.value = false }
  if (refresh && !signal.aborted) await load({ ...query.value, beforeId: undefined }, 'after-mutation')
}

async function confirmDelete() {
  const row = deleteTarget.value
  if (!row || deleting.value || signal.aborted) return
  deleting.value = true
  deleteFailure.value = ''
  notice.value = ''
  try {
    await adminDeleteArticle(row.id, signal)
    if (signal.aborted) return
    const deletedTitle = row.title
    deleteTarget.value = undefined
    noticeParams.value = { title: deletedTitle }
    notice.value = 'admin.inventory.deleted'
    deleting.value = false
    await load({ ...query.value, beforeId: undefined }, 'after-mutation')
  } catch (cause) {
    if (signal.aborted) return
    if (cause instanceof ApiError && cause.status === 401) {
      deleteTarget.value = undefined
      emit('session-lost', cause)
    } else {
      deleteFailure.value = 'admin.inventory.deleteFailed'
    }
  } finally { deleting.value = false }
}

const canExecutePurge = computed(() =>
  !!purgePreview.value && purgePreview.value.blockingCanvasCount === 0 &&
  purgeConfirmed.value && !purgePreviewLoading.value && !purgePreviewFailed.value && !purging.value,
)

async function executePurge() {
  const pending = purgeRetry.value
  const preview = purgePreview.value
  if (purging.value || reading.value || signal.aborted || (!pending && !canExecutePurge.value)) return
  const intent: AdminArticleTrashPurgeIntent = pending ?? {
    articleId: preview!.articleId,
    expectedRevision: preview!.expectedRevision,
    disposition: preview!.disposition,
    idempotencyKey: crypto.randomUUID(),
  }
  purgeFailure.value = ''
  restoreFailure.value = ''
  notice.value = ''
  purging.value = true
  let submitted = !!pending
  let refresh = false
  try {
    const proof = pending ? undefined : await requestTrashPurgeProof(intent, signal)
    signal.throwIfAborted()
    submitted = true
    const receipt = await executeTrashPurge(intent, proof, signal)
    if (signal.aborted) return
    purgeRetry.value = undefined
    purgeTarget.value = undefined
    noticeParams.value = { article: receipt.articleId, revision: String(receipt.expectedRevision) }
    notice.value = receipt.disposition === ArticleTrashPurgeDisposition.SealLedgerRetained
      ? 'admin.inventory.purgeSealDone' : 'admin.inventory.purgeHardDone'
    refresh = true
  } catch (cause) {
    if (signal.aborted) return
    if (cause instanceof ApiError && cause.status === 401) {
      purgeTarget.value = undefined
      emit('session-lost', cause)
    } else if (submitted && (!(cause instanceof ApiError) || cause.status >= 500)) {
      purgeTarget.value = undefined
      purgeRetry.value = intent
      purgeFailure.value = 'admin.inventory.purgeUnknown'
    } else {
      purgeRetry.value = undefined
      purgeTarget.value = undefined
      purgeFailure.value = 'admin.inventory.purgeFailed'
      refresh = true
    }
  } finally { purging.value = false }
  if (refresh && !signal.aborted) await load({ ...query.value, beforeId: undefined }, 'after-mutation')
}
</script>

<template>
  <section class="inventory" :aria-labelledby="headingId" :aria-busy="reading">
    <h2 :id="headingId" class="inventory-title">{{ t('admin.inventory.heading') }}</h2>
    <div class="inventory-toolbar">
      <form class="inventory-search" @submit.prevent="search()">
        <label :for="keywordId">{{ t('admin.inventory.keyword') }}</label>
        <FsusInput v-bind="keywordAttrs" :model-value="keyword" :disabled="mutating" clearable @update:model-value="value => keyword = String(value)" />
        <FsusButton native-type="submit" :disabled="mutating" :loading="searchLoading">{{ t('reading.searchLabel') }}</FsusButton>
      </form>
      <RouterLink v-if="!trash" :to="{ name: 'write' }" custom v-slot="{ href, navigate }">
        <FsusButton tag="a" variant="primary" class="inventory-write-link" v-bind="{ href }" @click="navigate">
          {{ t('admin.inventory.writeNew') }}
        </FsusButton>
      </RouterLink>
    </div>
    <div v-if="taxonomyFilter && !trash" class="inventory-filter-bar" role="status">
      <FsusTag size="sm" tone="info">
        {{ t('admin.inventory.taxonomyFilter', { kind: t(taxonomyFilter.kind === 'category' ? 'admin.taxonomy.kindCategory' : 'admin.taxonomy.kindTag'), name: taxonomyFilter.name }) }}
      </FsusTag>
      <FsusButton native-type="button" variant="ghost" size="sm" :disabled="mutating" @click="emit('clear-taxonomy-filter')">
        {{ t('admin.inventory.clearFilter') }}
      </FsusButton>
    </div>
    <FsusSkeleton v-if="reading && !page" :rows="4" />
    <FsusAlert v-if="failed" :title="t('admin.inventory.loadFailed')" tone="danger" :closable="false" />
    <FsusAlert v-if="restoreFailure" :title="t(restoreFailure)" tone="warning" :closable="false" />
    <FsusAlert v-if="purgeFailure" :title="t(purgeFailure)" tone="warning" :closable="false" />
    <p v-if="notice" class="inventory-status" role="status">{{ t(notice, noticeParams) }}</p>
    <FsusInlineActions v-if="retry">
      <FsusButton native-type="button" :loading="restoring" @click="restore()">{{ t('admin.inventory.check') }}</FsusButton>
    </FsusInlineActions>
    <FsusInlineActions v-if="purgeRetry">
      <FsusButton native-type="button" :loading="purging" @click="executePurge()">{{ t('admin.inventory.purgeCheck') }}</FsusButton>
    </FsusInlineActions>
    <template v-if="page">
      <p class="inventory-count" role="status">{{ t(query.trash ? (page.total === 1 ? 'admin.inventory.deletedOne' : 'admin.inventory.deletedMany') : (page.total === 1 ? 'admin.inventory.activeOne' : 'admin.inventory.activeMany'), { count: page.total }) }}</p>
      <FsusEmptyState v-if="!rows.length" :title="t(query.trash ? 'admin.articles.emptyTrash' : 'admin.articles.emptyArticles')" variant="compact" />
      <FsusTable v-else :data="rows" :columns="columns" row-key="id" class="inventory-table">
        <template #cell-title="{ row }">
          <div class="inventory-record">
            <div class="inventory-record-head">
              <strong>{{ row.title }}</strong>
              <FsusTag size="sm" :tone="stateTagTypes[row.state as AuthorArticleRow['state']]">
                {{ t(stateLabels[row.state as AuthorArticleRow['state']]) }}
              </FsusTag>
            </div>
            <div class="inventory-meta">{{ t('admin.inventory.row', { article: row.id, revision: String(row.revision), state: t(stateLabels[row.state as AuthorArticleRow['state']]) }) }}</div>
            <div v-if="row.category || row.tags.length" class="inventory-meta">{{ [row.category, ...row.tags].filter(Boolean).map((entry: { name: string }) => entry.name).join(' · ') }}</div>
          </div>
        </template>
        <template #cell-actions="{ row }">
          <FsusInlineActions v-if="query.trash">
            <FsusButton v-if="restoreAvailable || publicationAvailable" native-type="button" size="sm" :disabled="busy" @click="selected = row">
              {{ restoreAvailable ? t('admin.inventory.restoreDraft') : t('admin.inventory.review') }}
            </FsusButton>
            <FsusButton v-if="purgeAvailable" native-type="button" size="sm" variant="ghost" tone="danger" :disabled="busy" @click="purgeTarget = row">
              {{ t('admin.inventory.purgeAction') }}
            </FsusButton>
          </FsusInlineActions>
          <FsusInlineActions v-else>
            <FsusButton v-if="row.state === 'published'" tag="a" variant="ghost" size="sm" class="inventory-action-link" v-bind="{ href: `/article/${row.id}`, target: '_blank', rel: 'noopener' }">
              {{ t('account.message93') }}
            </FsusButton>
            <RouterLink :to="{ name: 'edit', params: { id: row.id } }" custom v-slot="{ href, navigate }">
              <FsusButton tag="a" variant="ghost" size="sm" class="inventory-action-link" v-bind="{ href }" @click="navigate">
                {{ t('admin.inventory.edit') }}
              </FsusButton>
            </RouterLink>
            <FsusButton native-type="button" size="sm" variant="ghost" tone="danger" :disabled="busy" @click="deleteFailure = ''; deleteTarget = row">
              {{ t('account.message94') }}
            </FsusButton>
          </FsusInlineActions>
        </template>
      </FsusTable>
      <FsusInlineActions v-if="query.beforeId || page.nextId" class="inventory-actions">
        <FsusButton v-if="query.beforeId" native-type="button" :disabled="busy" @click="load({ ...query, beforeId: undefined })">{{ t('admin.inventory.first') }}</FsusButton>
        <FsusButton v-if="page.nextId" native-type="button" :disabled="busy" @click="nextPage">{{ t('admin.taxonomy.m32') }}</FsusButton>
      </FsusInlineActions>
    </template>
    <FsusDialog :open="!!selected" :title="t('admin.inventory.restoreTitle')" width="min(30rem, 90vw)"
      :close-on-escape="!restoring" :close-on-click-backdrop="!restoring" :show-close="!restoring"
      @update:open="visible => { if (!visible && !restoring) selected = undefined }">
      <div class="inventory-dialog-body">
        <p v-if="selected">{{ t('admin.inventory.confirmDraft', { revision: String(selected.revision), title: selected.title }) }}</p>
        <div v-if="publication" class="inventory-publication">
          <p>{{ t('admin.inventory.confirmPublic', { revision: String(publication.sourceRevision), title: publication.title }) }}</p>
          <div class="inventory-field">
            <label for="admin-trash-publication-reason">{{ t('admin.inventory.reason') }}</label>
            <FsusInput v-bind="publicationReasonAttrs" :model-value="reason" :disabled="restoring" @update:model-value="value => reason = String(value)" />
          </div>
          <FsusInlineActions>
            <FsusButton native-type="button" :disabled="!isValidAdminArticleRollbackReason(reason.trim())" :loading="restoring" @click="restore(true)">
              {{ t('admin.inventory.restorePublic') }}
            </FsusButton>
          </FsusInlineActions>
        </div>
      </div>
      <template #footer>
        <FsusInlineActions>
          <FsusButton native-type="button" :disabled="restoring" @click="selected = undefined">{{ t('nav.cancel') }}</FsusButton>
          <FsusButton v-if="restoreAvailable" native-type="button" variant="primary" :loading="restoring" @click="restore()">{{ t('admin.inventory.restorePrivate') }}</FsusButton>
        </FsusInlineActions>
      </template>
    </FsusDialog>
    <FsusDialog :open="!!deleteTarget" :title="t('admin.inventory.deleteTitle')" width="min(28rem, 90vw)"
      :close-on-escape="!deleting" :close-on-click-backdrop="!deleting" :show-close="!deleting"
      @update:open="visible => { if (!visible && !deleting) deleteTarget = undefined }">
      <div v-if="deleteTarget" class="inventory-dialog-body">
        <FsusAlert v-if="deleteFailure" :title="t(deleteFailure)" tone="danger" :closable="false" />
        <p>{{ t('admin.inventory.deleteConfirm', { title: deleteTarget.title }) }}</p>
      </div>
      <template #footer>
        <FsusInlineActions>
          <FsusButton native-type="button" :disabled="deleting" @click="deleteTarget = undefined">{{ t('nav.cancel') }}</FsusButton>
          <FsusButton native-type="button" variant="danger" :loading="deleting" @click="confirmDelete">{{ t('admin.inventory.deleteAction') }}</FsusButton>
        </FsusInlineActions>
      </template>
    </FsusDialog>
    <FsusDialog :open="!!purgeTarget" :title="t('admin.inventory.purgeTitle')" width="min(30rem, 90vw)"
      :close-on-escape="!purging" :close-on-click-backdrop="!purging" :show-close="!purging"
      @update:open="visible => { if (!visible && !purging) purgeTarget = undefined }">
      <div v-if="purgeTarget" class="inventory-dialog-body">
        <FsusSkeleton v-if="purgePreviewLoading" :rows="2" />
        <FsusAlert v-else-if="purgePreviewFailed" :title="t('admin.inventory.purgePreviewFailed')" tone="danger" :closable="false" />
        <template v-else-if="purgePreview">
          <p>
            {{ t(purgePreview.disposition === ArticleTrashPurgeDisposition.SealLedgerRetained
              ? 'admin.inventory.purgeSealConfirm'
              : 'admin.inventory.purgeHardConfirm',
              { title: purgePreview.title, revision: String(purgePreview.expectedRevision) }) }}
          </p>
          <FsusAlert v-if="purgePreview.blockingCanvasCount > 0"
            :title="t('admin.inventory.purgeCanvasBlocked', { count: purgePreview.blockingCanvasCount })"
            tone="danger" :closable="false" />
          <FsusCheckbox v-else v-model="purgeConfirmed" :disabled="purging" :label="t('admin.inventory.purgeAcknowledge')" />
        </template>
      </div>
      <template #footer>
        <FsusInlineActions>
          <FsusButton native-type="button" :disabled="purging" @click="purgeTarget = undefined">{{ t('nav.cancel') }}</FsusButton>
          <FsusButton native-type="button" variant="danger" :disabled="!canExecutePurge" :loading="purging" @click="executePurge">
            {{ purgePreview?.disposition === ArticleTrashPurgeDisposition.SealLedgerRetained
              ? t('admin.inventory.purgeSealExecute')
              : t('admin.inventory.purgeHardExecute') }}
          </FsusButton>
        </FsusInlineActions>
      </template>
    </FsusDialog>
  </section>
</template>

<style scoped lang="scss">
@use '../admin-collection' as collection;
@use '../shared-fields' as fields;

.inventory-title { position: absolute; width: 1px; height: 1px; overflow: hidden; clip-path: inset(50%); white-space: nowrap; }
.inventory-toolbar {
  @include collection.toolbar;
}
.inventory-search { display: grid; grid-template-columns: auto minmax(12rem, 30rem) auto; align-items: center; justify-content: start; gap: var(--fsus-space-3); flex: 1 1 20rem; }
.inventory-write-link, .inventory-action-link { text-decoration: none; }
.inventory-filter-bar { display: flex; flex-wrap: wrap; align-items: center; gap: var(--fsus-space-2); }
.inventory-search label,
.inventory-field label {
  @include fields.admin-label;
}
.inventory-record { display: grid; gap: var(--fsus-space-1); min-inline-size: 0; white-space: normal; }
.inventory-record-head { display: flex; flex-wrap: wrap; align-items: center; gap: var(--fsus-space-2); }
.inventory-record-head > strong { color: var(--fsus-color-text-primary); font-weight: var(--fsus-typography-weight-medium); overflow-wrap: anywhere; }
.inventory-meta, .inventory-count, .inventory-status { color: var(--fsus-color-text-muted); font-size: var(--fsus-typography-caption-md-size); overflow-wrap: anywhere; }
.inventory-count, .inventory-status { margin: var(--fsus-space-1) 0; }
.inventory-table { min-inline-size: 0; }
.inventory-dialog-body, .inventory-publication, .inventory-field { display: grid; gap: var(--fsus-space-3); }
.inventory-dialog-body p { margin: 0; }
@media (max-width: 40rem) {
  .inventory-search { grid-template-columns: minmax(0, 1fr) auto; }
  .inventory-search label { grid-column: 1 / -1; }
}

.inventory { display: grid; gap: var(--fsus-space-3); overflow-wrap: anywhere; }
</style>
