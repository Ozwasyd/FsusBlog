<script setup lang="ts">
import { t } from '../siteLocale'
import { computed, nextTick, onScopeDispose, ref, shallowRef, watch } from 'vue'
import { FsusAlert, FsusButton, FsusDialog, FsusSelect, FsusSettingsSection } from '@ozwasyd/fsusui'
import { draftTaxonomy, taxonomyList, type DraftTaxonomy, type TaxonomySelection } from '../../../Contracts/taxonomy-client'
import type { TaxonomyListItem } from '../../../Contracts/taxonomy'
import { taxonomyMetadataAvailable, type AdminMetadataKind, type AdminTaxonomyMetadata } from '../../../Contracts/admin-tag-metadata'
import { ApiError } from '../../../Contracts/client'
import { invalidateSession } from '../session'
import AdminTagMetadata from './AdminTagMetadata.vue'

const props = defineProps<{ articleId: number; revision: bigint; identity: number; disabled: boolean }>()
const emit = defineEmits<{ change: [dirty: boolean]; save: [selection: TaxonomySelection]; stale: []; modalChange: [active: boolean] }>()
const original = shallowRef<DraftTaxonomy & { identity: number }>()
const categoryOptions = shallowRef<TaxonomyListItem[]>([])
const tagOptions = shallowRef<TaxonomyListItem[]>([])
const category = ref(0)
const tags = ref<number[]>([])
const canCreateCategory = ref(false)
const canCreateTag = ref(false)
const creatingKind = ref<AdminMetadataKind>()
const loading = ref(false)
const error = ref('')
const retry = ref(0)
const maxTags = 32
const categorySelectOptions = computed(() => [
  { value: 0, label: t('author.taxonomy.noCategory') },
  ...categoryOptions.value.map(item => ({ value: item.id, label: item.name })),
])
const tagSelectOptions = computed(() => tagOptions.value.map(item => ({
  value: item.id, label: item.name, disabled: tags.value.length >= maxTags && !tags.value.includes(item.id),
})))
const lifetime = new AbortController()
let opener: HTMLElement | undefined

const createDialogTitle = computed(() => creatingKind.value
  ? t('admin.taxonomy.m41', { kind: t(creatingKind.value === 'category' ? 'admin.taxonomy.kindCategory' : 'admin.taxonomy.kindTag') }) : '')
const selected = computed<TaxonomySelection>(() => ({ categoryId: category.value || null, tagIds: [...tags.value].sort((a, b) => a - b) }))
const dirty = computed(() => Boolean(original.value && (selected.value.categoryId !== original.value.categoryId || selected.value.tagIds.join(',') !== original.value.tagIds.join(','))))
const comparisonTaxonomy = computed(() => {
  const baseline = original.value
  if (!dirty.value || !baseline) return
  const named = (id: number, options: TaxonomyListItem[]) => options.find(item => item.id === id) ?? { id, name: `#${id}` }
  return {
    articleId: baseline.id, revision: baseline.revision, identity: baseline.identity,
    category: category.value ? named(category.value, categoryOptions.value) : null,
    tags: selected.value.tagIds.map(id => named(id, tagOptions.value)),
  }
})
defineExpose({ comparisonTaxonomy })

watch(dirty, value => emit('change', value), { flush: 'sync' })
watch(creatingKind, kind => emit('modalChange', kind !== undefined), { flush: 'sync' })
watch(() => [props.articleId, props.revision, props.identity, retry.value] as const, async ([article, revision, identity], __, cleanup) => {
  const request = new AbortController()
  cleanup(() => request.abort())
  creatingKind.value = original.value = undefined
  category.value = 0
  tags.value = []
  categoryOptions.value = tagOptions.value = []
  canCreateCategory.value = canCreateTag.value = false
  error.value = ''
  loading.value = true
  try {
    const [draft, categories, tagsForSite, categoryWritable, tagWritable] = await Promise.all([
      draftTaxonomy(article, revision, request.signal), taxonomyList('category', request.signal), taxonomyList('tag', request.signal),
      taxonomyMetadataAvailable('category', request.signal).catch(() => false), taxonomyMetadataAvailable('tag', request.signal).catch(() => false),
    ])
    if (request.signal.aborted) return
    categoryOptions.value = categories
    tagOptions.value = tagsForSite
    canCreateCategory.value = categoryWritable
    canCreateTag.value = tagWritable
    category.value = draft.categoryId ?? 0
    tags.value = [...draft.tagIds]
    original.value = { ...draft, identity }
  } catch (cause) {
    if (request.signal.aborted) return
    if (cause instanceof ApiError && cause.status === 409) {
      emit('stale')
      error.value = t('author.taxonomy.loadTheCurrentDraftRevisionToEditIts')
    } else error.value = t('author.taxonomy.couldNotLoadArticleClassification')
  } finally {
    if (!request.signal.aborted) loading.value = false
  }
}, { immediate: true })

onScopeDispose(() => { lifetime.abort(); emit('modalChange', false) })

function openCreate(kind: AdminMetadataKind, event?: Event) {
  if (props.disabled || creatingKind.value) return
  opener = event?.currentTarget instanceof HTMLElement ? event.currentTarget : undefined
  creatingKind.value = kind
}

async function closeCreate() {
  const previousOpener = opener
  opener = creatingKind.value = undefined
  await nextTick()
  if (previousOpener?.isConnected) previousOpener.focus({ preventScroll: true })
}

const mergeCreatedOption = (items: readonly TaxonomyListItem[], created: AdminTaxonomyMetadata): TaxonomyListItem[] =>
  items.some(item => item.id === created.id)
    ? items.map(item => item.id === created.id ? { ...item, name: created.name } : item)
    : [...items, { id: created.id, name: created.name, articleCount: 0 }]

async function handleCreated(created: AdminTaxonomyMetadata) {
  const kind = creatingKind.value
  if (!kind) return
  const target = kind === 'category' ? categoryOptions : tagOptions
  const refreshed = await taxonomyList(kind, lifetime.signal).catch(() => target.value)
  if (lifetime.signal.aborted) return
  target.value = mergeCreatedOption(refreshed, created)
  if (kind === 'category') category.value = created.id
  else if (!tags.value.includes(created.id) && tags.value.length < maxTags) tags.value = [...tags.value, created.id]
  await closeCreate()
}

const handleSessionLost = () => { void closeCreate(); invalidateSession() }
const reset = () => { category.value = original.value?.categoryId ?? 0; tags.value = [...(original.value?.tagIds ?? [])] }

function selectTags(value: unknown) {
  if (props.disabled || !Array.isArray(value) || value.length > maxTags ||
      !value.every((id): id is number => typeof id === 'number')) return
  tags.value = [...value]
}
</script>

<template>
  <FsusSettingsSection title="" v-bind="{ 'aria-labelledby': 'editor-taxonomy-title' }">
    <h3 id="editor-taxonomy-title" class="inspector-section-title">{{ t('author.taxonomy.classification') }}</h3>
    <p v-if="loading" class="taxonomy-status" role="status">{{ t('author.taxonomy.loadingClassification') }}</p>
    <template v-else-if="error">
      <FsusAlert :title="error" tone="danger" :closable="false" />
      <FsusButton size="sm" :disabled="props.disabled" @click="retry++">{{ t('author.taxonomy.retryClassification') }}</FsusButton>
    </template>
    <div v-else-if="original" class="taxonomy-fields">
      <div class="taxonomy-field">
        <div class="editor-taxonomy-label-row">
          <span class="taxonomy-field__label">{{ t('page.category') }}</span>
          <FsusButton v-if="canCreateCategory" native-type="button" variant="ghost" size="sm" :disabled="props.disabled || !!creatingKind" @click="openCreate('category', $event)">{{ t('admin.taxonomy.m41', { kind: t('admin.taxonomy.kindCategory') }) }}</FsusButton>
        </div>
        <FsusSelect v-bind="{ id: 'edit-category', 'aria-label': t('page.category') }"
          v-model="category" :options="categorySelectOptions" :disabled="props.disabled" filterable />
      </div>
      <div class="taxonomy-field">
        <div class="editor-taxonomy-label-row">
          <span class="taxonomy-field__label">{{ t('admin.taxonomy.m6') }}</span>
          <FsusButton v-if="canCreateTag" native-type="button" variant="ghost" size="sm" :disabled="props.disabled || !!creatingKind" @click="openCreate('tag', $event)">{{ t('admin.taxonomy.m41', { kind: t('admin.taxonomy.kindTag') }) }}</FsusButton>
        </div>
        <FsusSelect v-bind="{ id: 'edit-tags', 'aria-label': t('admin.taxonomy.m6') }" :model-value="tags" :options="tagSelectOptions"
          :disabled="props.disabled" multiple filterable @update:model-value="selectTags" />
      </div>
      <div class="editor-taxonomy-actions">
        <FsusButton size="sm" :disabled="props.disabled || !dirty" @click="emit('save', selected)">{{ t('author.taxonomy.saveClassification') }}</FsusButton>
        <FsusButton v-if="dirty" size="sm" :disabled="props.disabled" variant="ghost" @click="reset">{{ t('author.taxonomy.discardClassificationChanges') }}</FsusButton>
      </div>
    </div>
    <FsusDialog :open="creatingKind !== undefined" :title="createDialogTitle" width="min(30rem, 92vw)" @update:open="visible => { if (!visible) closeCreate() }">
      <AdminTagMetadata v-if="creatingKind" :key="`create-${creatingKind}`" :kind="creatingKind" :id="0" @close="closeCreate()" @saved="handleCreated" @session-lost="handleSessionLost" />
    </FsusDialog>
  </FsusSettingsSection>
</template>

<style scoped>
.taxonomy-status { margin: 0; color: var(--fsus-color-text-muted); font-size: var(--fsus-typography-caption-md-size); line-height: 1.5; }
.taxonomy-fields { display: grid; gap: var(--fsus-space-3); min-inline-size: 0; }
.taxonomy-field { display: grid; gap: var(--fsus-space-1); min-inline-size: 0; }
.taxonomy-field__label { font-size: var(--fsus-typography-caption-md-size); font-weight: 500; color: var(--fsus-color-text-muted); }
.editor-taxonomy-label-row { display: flex; align-items: center; justify-content: space-between; gap: var(--fsus-space-2); min-block-size: 1.75rem; }
</style>
