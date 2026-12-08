<script setup lang="ts">
import type { HTMLAttributes, InputHTMLAttributes } from 'vue'
import { t, type MessageKey } from '../siteLocale'
import { computed, nextTick, onBeforeUnmount, onMounted, ref, shallowRef, watch } from 'vue'
import {
  FsusAlert, FsusButton, FsusDialog, FsusEmptyState, FsusInlineActions,
  FsusInput, FsusSettingsSection, FsusSkeleton, FsusTable, type FsusTableColumnDef,
} from '@ozwasyd/fsusui'
import { ApiError } from '../../contracts/aeds'
import { readAdminTaxonomy, type AdminTaxonomyItem, type AdminTaxonomyPage } from '../../contracts/admin-taxonomy'
import { deleteTaxonomy, taxonomyMetadataAvailable } from '../../contracts/admin-tag-metadata'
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

const tableRows = computed(() => [...filteredItems.value])
const tableColumns = computed<FsusTableColumnDef[]>(() => [
  { key: 'name', prop: 'name', label: kind.value === 'categories' ? t('page.category') : t('page.tag'), minWidth: 160 },
  { key: 'published', label: t('admin.taxonomy.m15'), width: 108 },
  { key: 'otherStates', label: t('admin.taxonomy.otherStates'), minWidth: 180 },
  { key: 'actions', label: t('admin.articles.actions'), minWidth: 210 },
])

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
  <FsusSettingsSection
    class="admin-taxonomy"
    :title="t('admin.taxonomy.m3')"
    v-bind="({ ...({ 'aria-busy': pending }), 'data-fsus-density': 'compact' }) as HTMLAttributes"
  >
    <template #actions>
      <FsusButton class="taxonomy-refresh" variant="ghost" :disabled="pending || edited !== undefined" @click="load(pageNumber)">{{ t('admin.articles.refresh') }}</FsusButton>
    </template>

    <div ref="heading" class="taxonomy-body" tabindex="-1">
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

        <FsusEmptyState v-if="page.items.length === 0" :title="kind === 'categories' ? t('admin.taxonomy.m10') : t('admin.taxonomy.m11')" variant="compact" />
        <FsusEmptyState v-else-if="filteredItems.length === 0" :title="t('admin.taxonomy.noSearchMatch', { kind: kindLabel })" variant="compact" />
        <FsusTable
          v-else
          class="taxonomy-table"
          :data="tableRows"
          :columns="tableColumns"
          row-key="id"
          v-bind="({ 'aria-label': t('admin.taxonomy.m12'), 'aria-describedby': `taxonomy-count-notes-${kind}` }) as HTMLAttributes"
        >
          <template #cell-name="{ row }">
            <span class="taxonomy-name">{{ (row as AdminTaxonomyItem).name }}</span>
          </template>
          <template #cell-published="{ row }">
            <FsusButton
              v-if="(row as AdminTaxonomyItem).published > 0"
              variant="ghost"
              size="sm"
              class="taxonomy-count-link"
              @click="viewLinkedArticles(row as AdminTaxonomyItem)"
            >
              {{ (row as AdminTaxonomyItem).published }}
            </FsusButton>
            <span v-else class="taxonomy-count-zero">0</span>
          </template>
          <template #cell-otherStates="{ row }">
            <span class="taxonomy-other-states">{{ formatOtherStates(row as AdminTaxonomyItem) }}</span>
          </template>
          <template #cell-actions="{ row }">
            <FsusInlineActions class="taxonomy-actions">
              <FsusButton variant="ghost" size="sm" @click="viewLinkedArticles(row as AdminTaxonomyItem)">{{ t('admin.taxonomy.viewArticles') }}</FsusButton>
              <FsusButton v-if="canEditMetadata" variant="ghost" size="sm" :disabled="edited !== undefined" @click="openEditor((row as AdminTaxonomyItem).id, $event)">{{ t('admin.inventory.edit') }}</FsusButton>
              <FsusButton v-if="canEditMetadata" size="sm" variant="ghost" tone="danger" :disabled="deleting" @click="openDelete(row as AdminTaxonomyItem, $event)">{{ t('account.message94') }}</FsusButton>
            </FsusInlineActions>
          </template>
        </FsusTable>

        <p v-if="page.items.length" :id="`taxonomy-count-notes-${kind}`" class="taxonomy-notes">
          {{ t('admin.taxonomy.m51', { kind: kindLabel }) }}
        </p>

        <nav v-if="pageNumber > 0 || page.nextId !== null" class="taxonomy-pager" :aria-label="t('admin.taxonomy.m30')">
          <FsusInlineActions>
            <FsusButton :disabled="pageNumber === 0" @click="load(pageNumber - 1)">{{ t('admin.taxonomy.m31') }}</FsusButton>
            <span class="taxonomy-page-status" role="status">{{ t('reading.pageNumber', { page: pageNumber + 1 }) }}</span>
            <FsusButton :disabled="page.nextId === null" @click="next">{{ t('admin.taxonomy.m32') }}</FsusButton>
          </FsusInlineActions>
        </nav>
      </template>
    </div>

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

.taxonomy-body { display: grid; gap: var(--fsus-space-3); min-inline-size: 0; }
.taxonomy-body:focus { outline: none; }
.taxonomy-toolbar { @include collection.toolbar; }
.taxonomy-search-input { flex: 1 1 14rem; max-inline-size: 22rem; }
.taxonomy-status, .taxonomy-notes { margin: 0; font-size: var(--fsus-typography-caption-md-size); color: var(--fsus-color-text-quiet); }
.taxonomy-table { min-inline-size: 0; }
.taxonomy-name { color: var(--fsus-color-text-primary); font-weight: var(--fsus-typography-weight-medium); overflow-wrap: anywhere; }
.taxonomy-count-link { font-variant-numeric: tabular-nums; }
.taxonomy-count-zero { font-variant-numeric: tabular-nums; color: var(--fsus-color-text-quiet); }
.taxonomy-other-states { color: var(--fsus-color-text-quiet); font-size: var(--fsus-typography-caption-md-size); font-variant-numeric: tabular-nums; }
.taxonomy-actions { flex-wrap: wrap; }
.taxonomy-pager { display: flex; flex-wrap: wrap; align-items: center; gap: var(--fsus-space-3); }
.taxonomy-page-status { font-size: var(--fsus-typography-caption-md-size); font-variant-numeric: tabular-nums; color: var(--fsus-color-text-quiet); }
.taxonomy-delete-body { display: grid; gap: var(--fsus-space-3); }
.taxonomy-delete-body p { margin: 0; color: var(--fsus-color-text-primary); line-height: 1.5; }
</style>
