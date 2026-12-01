<script setup lang="ts">
import type { HTMLAttributes, InputHTMLAttributes } from 'vue'
import { t, type MessageKey } from '../siteLocale'
import { computed, nextTick, onBeforeUnmount, onMounted, ref, shallowRef, watch } from 'vue'
import {
  FsusAlert, FsusButton, FsusDialog, FsusEmptyState, FsusInlineActions,
  FsusInput, FsusSettingsSection, FsusSkeleton,
} from '@ozwasyd/fsusui'
import { ApiError } from '../../../Contracts/aeds'
import { readAdminTaxonomy, type AdminTaxonomyItem, type AdminTaxonomyPage } from '../../../Contracts/admin-taxonomy'
import { deleteTaxonomy, taxonomyMetadataAvailable } from '../../../Contracts/admin-tag-metadata'
import AdminTagMetadata from './AdminTagMetadata.vue'

type TaxonomyKind = Parameters<typeof readAdminTaxonomy>[0]

const props = defineProps<{ initialKind: TaxonomyKind; active: boolean }>()
const emit = defineEmits<{
  'session-lost': [error: ApiError]
  'view-articles': [filter: { kind: 'category' | 'tag'; id: number; name: string }]
}>()
const kind = ref<TaxonomyKind>(props.initialKind)
const metadataKind = computed<'category' | 'tag'>(() => kind.value === 'categories' ? 'category' : 'tag')
const kindLabel = computed(() => t(kind.value === 'categories' ? 'admin.taxonomy.kindCategory' : 'admin.taxonomy.kindTag'))
const page = shallowRef<AdminTaxonomyPage>()
const cursors = shallowRef<readonly (number | null)[]>([null])
const pageNumber = ref(0)
const pending = ref(false)
const failure = ref<'request'>()
const canEditMetadata = ref(false)
const searchQuery = ref('')
const edited = ref<number>()
const deleteTarget = shallowRef<AdminTaxonomyItem>()
const deleting = ref(false)
const deleteError = ref('')
const notice = ref<{ key: MessageKey; kind: TaxonomyKind; name?: string }>()
const heading = ref<HTMLElement>()
let opener: HTMLElement | undefined
let deleteOpener: HTMLElement | undefined
let request: AbortController | undefined
let deleteController: AbortController | undefined
let viewGeneration = 0

const filteredItems = computed(() => {
  const items = page.value?.items ?? []
  const query = searchQuery.value.trim().toLocaleLowerCase()
  if (!query) return items
  return items.filter(item => item.name.toLocaleLowerCase().includes(query))
})

const editorTitle = computed(() => {
  if (edited.value === undefined) return ''
  return edited.value === 0
    ? t('admin.taxonomy.m41', { kind: kindLabel.value })
    : t('admin.tagMetadata.m8', { kind: kindLabel.value })
})
const searchInputAttrs = computed(() => ({
  'aria-label': t('admin.taxonomy.searchPlaceholder', { kind: kindLabel.value }),
}) satisfies InputHTMLAttributes)

async function load(index: number) {
  viewGeneration++
  request?.abort()
  const current = new AbortController()
  const listKind = kind.value
  const itemKind = metadataKind.value
  request = current
  page.value = undefined
  edited.value = undefined
  deleteTarget.value = undefined
  deleteError.value = ''
  canEditMetadata.value = false
  failure.value = undefined
  pageNumber.value = index
  pending.value = true
  try {
    const [data, enabled] = await Promise.all([
      readAdminTaxonomy(listKind, cursors.value[index] ?? null, current.signal),
      taxonomyMetadataAvailable(itemKind, current.signal).catch(() => false),
    ])
    if (current.signal.aborted) return
    page.value = data
    canEditMetadata.value = enabled
  } catch (error) {
    if (current.signal.aborted) return
    if (error instanceof ApiError && error.status === 401) emit('session-lost', error)
    else failure.value = 'request'
  } finally {
    if (request === current) {
      request = undefined
      pending.value = false
    }
  }
}

function openEditor(id: number, event?: Event) {
  if (edited.value !== undefined || !canEditMetadata.value) return
  edited.value = id
  notice.value = undefined
  opener = event?.currentTarget instanceof HTMLElement ? event.currentTarget : undefined
}

async function closeEditor(saved: boolean) {
  const id = edited.value
  if (id === undefined) return
  const previousOpener = opener
  opener = undefined
  edited.value = undefined
  let replacement: Promise<void> | undefined
  if (saved) {
    notice.value = id === 0 ? { key: 'admin.taxonomy.m39', kind: kind.value } : { key: 'admin.taxonomy.m40', kind: kind.value }
    replacement = load(pageNumber.value)
  }
  const view = viewGeneration
  await replacement
  await nextTick()
  if (viewGeneration !== view || edited.value !== undefined) return
  if (previousOpener?.isConnected) previousOpener.focus()
  else heading.value?.focus()
}

function openDelete(item: AdminTaxonomyItem, event?: Event) {
  if (deleting.value || !canEditMetadata.value) return
  deleteError.value = ''
  deleteOpener = event?.currentTarget instanceof HTMLElement ? event.currentTarget : undefined
  deleteTarget.value = item
}

async function closeDelete() {
  if (deleting.value) return
  const previousOpener = deleteOpener
  deleteOpener = undefined
  deleteTarget.value = undefined
  deleteError.value = ''
  await nextTick()
  if (previousOpener?.isConnected) previousOpener.focus({ preventScroll: true })
}

async function confirmDelete() {
  const item = deleteTarget.value
  if (!item || deleting.value || item.retainedArticles> 0) return
  deleting.value = true
  deleteError.value = ''
  deleteController?.abort()
  const controller = new AbortController()
  deleteController = controller
  try {
    await deleteTaxonomy(metadataKind.value, item.id, controller.signal)
    if (controller.signal.aborted) return
    const deletedName = item.name
    const targetPage = page.value && page.value.items.length <= 1 && pageNumber.value> 0
      ? pageNumber.value - 1
      : pageNumber.value
    if (targetPage < pageNumber.value) cursors.value = cursors.value.slice(0, targetPage + 1)
    deleteOpener = undefined
    deleteTarget.value = undefined
    notice.value = { key: 'admin.taxonomy.deleted', kind: kind.value, name: deletedName }
    const view = viewGeneration
    await load(targetPage)
    await nextTick()
    if (viewGeneration === view + 1) heading.value?.focus()
  } catch (error) {
    if (controller.signal.aborted) return
    if (error instanceof ApiError && error.status === 401) {
      deleteOpener = undefined
      deleteTarget.value = undefined
      emit('session-lost', error)
    } else if (error instanceof ApiError && error.status === 409) {
      deleteError.value = error.message
    } else {
      deleteError.value = t('admin.taxonomy.deleteFailed', { kind: kindLabel.value })
    }
  } finally {
    if (deleteController === controller) deleteController = undefined
    deleting.value = false
  }
}

function viewLinkedArticles(item: AdminTaxonomyItem) {
  deleteOpener = undefined
  deleteTarget.value = undefined
  emit('view-articles', { kind: metadataKind.value, id: item.id, name: item.name })
}

function formatOtherStates(item: AdminTaxonomyItem) {
  if (item.drafts === 0 && item.scheduled === 0 && item.retracted === 0 && item.deleted === 0 && item.retainedArticles === item.published) {
    return t('admin.taxonomy.noOtherStates')
  }
  return t('admin.taxonomy.otherStateSummary', {
    drafts: item.drafts,
    scheduled: item.scheduled,
    retracted: item.retracted,
    deleted: item.deleted,
    retained: item.retainedArticles,
  })
}

function next() {
  if (pending.value || !page.value?.nextId) return
  cursors.value = [...cursors.value.slice(0, pageNumber.value + 1), page.value.nextId]
  void load(pageNumber.value + 1)
}

onMounted(() => { void load(0) })
watch(() => props.active, active => {
  if (!active || edited.value !== undefined || deleteTarget.value !== undefined) return
  cursors.value = [null]
  notice.value = undefined
  void load(0)
})
onBeforeUnmount(() => {
  viewGeneration++
  request?.abort()
  deleteController?.abort()
})
</script>

<template>
  <FsusSettingsSection class="admin-taxonomy" v-bind="({ ...({ 'aria-busy': pending }), 'data-fsus-density': 'compact', 'aria-labelledby': `admin-taxonomy-heading-${kind}` }) as HTMLAttributes">
    <header class="admin-section-header"><div><h2><span :id="`admin-taxonomy-heading-${kind}`" ref="heading" tabindex="-1">{{ t('admin.taxonomy.m3') }}</span></h2></div><div class="admin-section-actions"><FsusButton class="taxonomy-refresh" variant="ghost" :disabled="pending || edited !== undefined" @click="load(pageNumber)">{{ t('admin.articles.refresh') }}</FsusButton></div></header>

    <p v-if="notice" class="taxonomy-status" role="status">
      {{ notice.name
        ? t(notice.key, { kind: t(notice.kind === 'categories' ? 'page.category' : 'page.tag'), name: notice.name })
        : t(notice.key, { label: t(notice.kind === 'categories' ? 'page.category' : 'page.tag') }) }}
    </p>
    <FsusSkeleton v-if="pending" animated />
    <FsusAlert v-else-if="failure === 'request'" :title="t('admin.taxonomy.m8')" tone="danger" :closable="false" show-icon>
      <FsusButton variant="ghost" @click="load(pageNumber)">{{ t('nav.retry') }}</FsusButton>
    </FsusAlert>
    <template v-else-if="page">
      <div class="taxonomy-toolbar">
        <FsusInput :model-value="searchQuery" @update:model-value="value => searchQuery = String(value)" class="taxonomy-search-input"
          :placeholder="t('admin.taxonomy.searchPlaceholder', { kind: kindLabel })"
          v-bind="searchInputAttrs" clearable />
        <FsusButton v-if="canEditMetadata" variant="primary" :disabled="edited !== undefined" @click="openEditor(0, $event)">
          {{ t('admin.taxonomy.m41', { kind: kindLabel }) }}
        </FsusButton>
      </div>

      <FsusEmptyState v-if="page.items.length === 0" :title="kind === 'categories' ? t('admin.taxonomy.m10') : t('admin.taxonomy.m11')" />
      <FsusEmptyState v-else-if="filteredItems.length === 0" :title="t('admin.taxonomy.noSearchMatch', { kind: kindLabel })" />
      <div v-else class="taxonomy-table-scroll" tabindex="0" role="region" :aria-label="t('admin.taxonomy.m12')" :aria-describedby="`taxonomy-count-notes-${kind}`">
        <table>
          <thead>
            <tr>
              <th scope="col">{{ kind === 'categories' ? t('page.category') : t('page.tag') }}</th>
              <th scope="col">{{ t('admin.taxonomy.m15') }}</th>
              <th scope="col">{{ t('admin.taxonomy.otherStates') }}</th>
              <th scope="col">{{ t('admin.articles.actions') }}</th>
            </tr>
          </thead>
          <tbody>
            <tr v-for="item in filteredItems" :key="item.id">
              <th scope="row">{{ item.name }}</th>
              <td>
                <FsusButton v-if="item.published> 0" variant="ghost" size="sm" class="taxonomy-count-link" @click="viewLinkedArticles(item)">{{ item.published }}</FsusButton>
                <span v-else>0</span>
              </td>
              <td class="taxonomy-other-states">{{ formatOtherStates(item) }}</td>
              <td class="taxonomy-row-actions">
                <FsusInlineActions class="taxonomy-actions">
                  <FsusButton variant="ghost" size="sm" @click="viewLinkedArticles(item)">{{ t('admin.taxonomy.viewArticles') }}</FsusButton>
                  <FsusButton v-if="canEditMetadata" variant="ghost" size="sm" :disabled="edited !== undefined" @click="openEditor(item.id, $event)">{{ t('admin.inventory.edit') }}</FsusButton>
                  <FsusButton v-if="canEditMetadata" size="sm" variant="ghost" tone="danger" :disabled="deleting" @click="openDelete(item, $event)">{{ t('account.message94') }}</FsusButton>
                </FsusInlineActions>
              </td>
            </tr>
          </tbody>
        </table>
      </div>

      <p v-if="page.items.length" :id="`taxonomy-count-notes-${kind}`" class="taxonomy-notes">
        <span class="taxonomy-scroll-note">{{ t('admin.taxonomy.m50') }}</span>
        {{ t('admin.taxonomy.m51', { kind: kindLabel }) }}
      </p>

      <nav v-if="pageNumber> 0 || page.nextId !== null" class="taxonomy-actions" :aria-label="t('admin.taxonomy.m30')">
        <FsusInlineActions>
          <FsusButton :disabled="pageNumber === 0" @click="load(pageNumber - 1)">{{ t('admin.taxonomy.m31') }}</FsusButton>
          <span class="taxonomy-page-status" role="status">{{ t('reading.pageNumber', { page: pageNumber + 1 }) }}</span>
          <FsusButton :disabled="page.nextId === null" @click="next">{{ t('admin.taxonomy.m32') }}</FsusButton>
        </FsusInlineActions>
      </nav>
    </template>

    <FsusDialog :open="edited !== undefined" :title="editorTitle" width="min(30rem, 92vw)"
      @update:open="visible => { if (!visible) closeEditor(false) }">
      <AdminTagMetadata v-if="edited !== undefined" :key="`${kind}:${edited}`" :kind="metadataKind" :id="edited"
        @close="closeEditor(false)" @saved="closeEditor(true)" @session-lost="emit('session-lost', $event)" />
    </FsusDialog>

    <FsusDialog :open="!!deleteTarget" :title="t('admin.taxonomy.deleteTitle', { kind: kindLabel })" width="min(28rem, 92vw)"
      :close-on-escape="!deleting" :close-on-click-backdrop="!deleting" :show-close="!deleting"
      @update:open="visible => { if (!visible) void closeDelete() }">
      <div v-if="deleteTarget" class="taxonomy-delete-body">
        <FsusAlert v-if="deleteError" :title="deleteError" tone="danger" :closable="false" />
        <p v-if="deleteTarget.retainedArticles> 0">{{ t('admin.taxonomy.deleteBlocked', { kind: kindLabel, name: deleteTarget.name, count: deleteTarget.retainedArticles }) }}</p>
        <p v-else>{{ t('admin.taxonomy.deleteConfirm', { kind: kindLabel, name: deleteTarget.name }) }}</p>
      </div>
      <template #footer>
        <FsusInlineActions>
          <FsusButton :disabled="deleting" @click="closeDelete">{{ t('nav.cancel') }}</FsusButton>
          <FsusButton v-if="deleteTarget && deleteTarget.retainedArticles> 0" variant="primary" @click="viewLinkedArticles(deleteTarget)">{{ t('admin.taxonomy.goViewArticles') }}</FsusButton>
          <FsusButton v-else-if="deleteTarget" variant="danger" :loading="deleting" @click="confirmDelete">{{ t('admin.taxonomy.deleteAction') }}</FsusButton>
        </FsusInlineActions>
      </template>
    </FsusDialog>
  </FsusSettingsSection>
</template>

<style scoped lang="scss">
@use '../admin-collection' as collection;
.admin-taxonomy h2 { font-size: var(--fsus-typography-heading-sm-size); margin: 0; }
.taxonomy-toolbar { @include collection.toolbar; margin-block-end: var(--fsus-space-3); }
.taxonomy-search-input { flex: 1 1 14rem; max-width: 22rem; }
.taxonomy-status, .taxonomy-notes { margin: 0; font-size: var(--fsus-typography-caption-md-size); color: var(--fsus-color-text-quiet); }
.taxonomy-status { margin-block-end: var(--fsus-space-3); }
.taxonomy-notes { margin-block-start: var(--fsus-space-3); }
.taxonomy-actions { display: flex; flex-wrap: wrap; align-items: center; gap: 10px; }
.taxonomy-table-scroll { overflow-x: auto; border: 1px solid var(--fsus-color-border-lighter); border-radius: var(--fsus-radius-panel, 12px); background: var(--fsus-color-surface-base); }
.taxonomy-table-scroll:focus-visible { outline: 2px solid var(--fsus-color-action-primary); outline-offset: 2px; }
.taxonomy-page-status { font-size: var(--fsus-typography-caption-md-size); font-variant-numeric: tabular-nums; color: var(--fsus-color-text-quiet); }
.taxonomy-scroll-note { display: none; }
table { width: 100%; border-collapse: collapse; font-variant-numeric: tabular-nums; }
th, td { padding: 10px 14px; text-align: start; border-block-start: 1px solid var(--fsus-color-border-lighter); white-space: nowrap; font-size: var(--fsus-typography-caption-md-size); }
thead th { border-block-start: none; background: var(--fsus-color-surface-raised, var(--fsus-color-fill-light)); color: var(--fsus-color-text-quiet); font-weight: 600; }
tbody tr:hover { background: var(--fsus-color-fill-light); }
th:first-child { min-width: 8rem; max-width: 18rem; white-space: normal; overflow-wrap: anywhere; color: var(--fsus-color-text-primary); }
.taxonomy-count-link { padding: 0 4px; min-height: auto; font-variant-numeric: tabular-nums; }
.taxonomy-other-states { color: var(--fsus-color-text-quiet); white-space: nowrap; }
.taxonomy-row-actions { white-space: nowrap; }
.taxonomy-row-actions> .taxonomy-actions { flex-wrap: nowrap; }
.taxonomy-delete-body { display: grid; gap: 10px; }
.taxonomy-delete-body p { margin: 0; color: var(--fsus-color-text-primary); line-height: 1.5; }
@media (max-width: 46rem) { .taxonomy-scroll-note { display: inline; } }

.admin-section-header { display: flex; align-items: flex-start; justify-content: space-between; flex-wrap: wrap; gap: var(--fsus-space-3); margin-block-end: var(--fsus-space-4); }
.admin-section-header > div:first-child { flex: 1 1 16rem; min-width: 0; }
.admin-section-header h2 { margin: 0; font-size: var(--fsus-typography-heading-sm-size); }
.admin-section-header p { margin: var(--fsus-space-1) 0 0; color: var(--fsus-color-text-quiet); font-size: var(--fsus-typography-caption-md-size); }
.admin-section-actions { display: flex; align-items: center; gap: var(--fsus-space-2); }
</style>
