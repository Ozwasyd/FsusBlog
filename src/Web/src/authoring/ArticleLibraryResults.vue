<script setup lang="ts">
import { t } from '../siteLocale'
import { computed, nextTick, reactive, ref, shallowRef, watch } from 'vue'
import { FsusButton, FsusInput, FsusSelect, FsusFormItem } from '@ozwasyd/fsusui'
import { listAuthorArticles, type AuthorArticlePage, type AuthorArticleRow, type AuthorArticleState } from '../../../Contracts/author-articles'
import { taxonomyList } from '../../../Contracts/taxonomy-client'
import type { TaxonomyKind, TaxonomyListItem } from '../../../Contracts/taxonomy'
import { WireLimits } from '../../../Contracts/wire.generated'
import { currentAuthorSession as currentSession, identityEpoch } from '../session'
import { moveLibraryFocus } from './articleLibraryKeyboard'

type Scope = Exclude<AuthorArticleState, 'deleted'> | ''
const props = defineProps<{ articleId?: number; articleRevision?: bigint; disabled: boolean }>()
const emit = defineEmits<{ open: [articleId: number, separate: boolean] }>()

const states: Record<Exclude<AuthorArticleState, 'deleted'>, string> = {
  get draft() { return t('admin.taxonomy.m16') }, get scheduled() { return t('author.authorTextSearch.scheduled') }, get published() { return t('admin.taxonomy.m15') }, get retracted() { return t('author.authorTextSearch.withdrawn') },
}
const filters = computed(() => Object.entries(states))
const keyword = ref('')
const scope = ref<Scope>('')
const taxonomyFilters = computed(() => [['category', t('page.category')], ['tag', t('page.tag')]] as const)
const taxonomy = reactive<Record<TaxonomyKind, TaxonomyListItem[]>>({ category: [], tag: [] })
const selectedTaxonomy = reactive({ category: 0, tag: 0 })
const query = shallowRef<{ keyword: string; state: Scope; category: number; tag: number; cursors: readonly (number | undefined)[] }>({
  keyword: '', state: '', category: 0, tag: 0, cursors: [undefined],
})
const page = shallowRef<AuthorArticlePage>()
const currentRow = shallowRef<AuthorArticleRow>()
const loading = ref(false)
const currentLoading = ref(false)
const failed = ref(false)
const moveFocus = ref(false)
const retry = ref(0)
const search = ref<InstanceType<typeof FsusInput>>()
const results = ref<HTMLElement>()
const current = computed(() => props.articleId && props.articleId > 0 ? props.articleId : undefined)
const rows = computed(() => {
  const active = currentRow.value
  const items = page.value?.items ?? []
  if (!active) return items
  if (items.some(item => item.id === active.id)) return items.map(item => item.id === active.id ? active : item)
  return [active, ...items]
})
defineExpose({ focus: () => search.value?.focus() })

watch(identityEpoch, (_, __, cleanup) => {
  const controller = new AbortController()
  cleanup(() => controller.abort())
  for (const [kind] of taxonomyFilters.value) {
    taxonomy[kind] = []
    if (currentSession.value?.canAuthor) void taxonomyList(kind, controller.signal).then(items => {
      if (!controller.signal.aborted) taxonomy[kind] = items
    }, () => {})
  }
}, { immediate: true, flush: 'sync' })

watch([query, identityEpoch, () => currentSession.value?.siteSessionId, retry], async ([scope, epoch, handle], _, cleanup) => {
  page.value = undefined
  failed.value = false
  loading.value = false
  const session = currentSession.value
  if (!handle || !session?.canAuthor || session.expiresAt <= Date.now()) return
  const controller = new AbortController()
  cleanup(() => controller.abort())
  const valid = () => !controller.signal.aborted && identityEpoch.value === epoch && currentSession.value?.siteSessionId === handle
  loading.value = true
  try {
    const response = await listAuthorArticles({ trash: false, keyword: scope.keyword, state: scope.state || undefined,
      categoryId: scope.category || undefined, tagId: scope.tag || undefined, beforeId: scope.cursors.at(-1) }, controller.signal, handle)
    if (valid()) {
      page.value = response
      if (moveFocus.value) {
        moveFocus.value = false
        await nextTick()
        if (valid()) results.value?.querySelector<HTMLButtonElement>('button:not([disabled])')?.focus()
      }
    }
  } catch {
    if (valid()) failed.value = true
  } finally {
    if (valid()) loading.value = false
  }
}, { immediate: true, flush: 'sync' })

watch([current, () => props.articleRevision, identityEpoch, () => currentSession.value?.siteSessionId, retry], async ([id, revision, epoch, handle], _, cleanup) => {
  currentRow.value = undefined
  currentLoading.value = false
  const session = currentSession.value
  if (!id || !handle || !session?.canAuthor || session.expiresAt <= Date.now()) return
  const controller = new AbortController()
  cleanup(() => controller.abort())
  const valid = () => !controller.signal.aborted && identityEpoch.value === epoch && id === current.value &&
    props.articleRevision === revision && currentSession.value?.siteSessionId === handle
  currentLoading.value = true
  try {
    const response = await listAuthorArticles({ trash: false, articleId: id }, controller.signal, handle)
    if (valid()) currentRow.value = response.items[0]
  } catch {
    // The active article can be absent after a permission or lifecycle change.
  } finally {
    if (valid()) currentLoading.value = false
  }
}, { immediate: true, flush: 'sync' })

function applyFilters() {
  const value = keyword.value.trim()
  const { category, tag } = selectedTaxonomy
  if (value === query.value.keyword && scope.value === query.value.state && category === query.value.category &&
      tag === query.value.tag && query.value.cursors.length === 1) return
  query.value = { keyword: value, state: scope.value, category, tag, cursors: [undefined] }
}

async function movePage(next: boolean) {
  const cursor = page.value?.nextId
  const cursors = query.value.cursors
  if (loading.value || (next ? !cursor : cursors.length === 1)) return
  moveFocus.value = true
  query.value = { ...query.value, cursors: next ? [...cursors, cursor ?? undefined] : cursors.slice(0, -1) }
  await nextTick()
  search.value?.focus()
}

function openWithModifier(event: KeyboardEvent, id: number) {
  if (event.key !== 'Enter' || !(event.ctrlKey || event.metaKey) || props.disabled) return
  event.preventDefault()
  emit('open', id, true)
}

function stateLabel(item: AuthorArticleRow) {
  return item.state === 'deleted' ? '' : states[item.state]
}
</script>

<template>
  <form class="library-filter" @submit.prevent="applyFilters">
    <FsusFormItem :label="t('author.articleLibraryResults.search.article.titles')">
      <FsusInput ref="search" :model-value="keyword" @update:model-value="keyword = String($event)" v-bind="{ maxlength: WireLimits.AuthorArticleKeywordChars }" />
    </FsusFormItem>
    <div class="library-field">
      <label for="article-library-state">{{ t('author.articleLibraryResults.status') }}</label>
      <select id="article-library-state" v-model="scope" class="library-select">
        <option value="">{{ t('author.articleLibraryRail.all.articles') }}</option>
        <option v-for="[value, label] in filters" :key="value" :value="value">{{ label }}</option>
      </select>
    </div>
    <template v-for="[kind, label] in taxonomyFilters" :key="kind">
      <div v-if="taxonomy[kind].length" class="library-field">
        <span class="library-field__label">{{ label }}</span>
        <FsusSelect v-model="selectedTaxonomy[kind]" filterable
          :options="[{ value: 0, label: kind === 'category' ? t('author.articleLibraryResults.all.categories') : t('author.articleLibraryResults.all.tags') },
            ...taxonomy[kind].map(item => ({ value: item.id, label: item.name }))]" v-bind="{ 'aria-label': label }" />
      </div>
    </template>
    <div class="library-filter__actions">
      <FsusButton native-type="submit" size="sm">{{ t('author.articleLibraryResults.filter.articles') }}</FsusButton>
    </div>
  </form>
  <p v-if="loading || currentLoading" class="library-status" role="status">{{ t('page.loadingArticles') }}</p>
  <p v-if="failed" class="library-error" role="alert">{{ t('author.articleLibraryResults.could.not.load.articles') }}</p>
  <div v-if="failed" class="library-retry">
    <FsusButton variant="ghost" size="sm" @click="retry++">{{ t('author.articleLibraryResults.retry.articles') }}</FsusButton>
  </div>
  <p v-if="!loading && !failed && page?.items.length === 0" class="library-status" role="status">{{ t('author.savedViewPanel.no.matching.articles') }}</p>
  <ul v-if="rows.length" ref="results" class="library-results" :aria-label="t('author.articleLibraryResults.article.results')" @keydown="moveLibraryFocus($event, results)">
    <li v-for="row in rows" :key="row.id">
      <button type="button" :disabled="disabled" :aria-current="row.id === current ? 'true' : undefined"
        @click="emit('open', row.id, false)" @keydown="openWithModifier($event, row.id)">
        <span>{{ row.title }}</span><small>{{ stateLabel(row) }}</small>
      </button>
    </li>
  </ul>
  <div v-if="query.cursors.length > 1 || page?.nextId" class="library-pages">
    <FsusButton variant="ghost" size="sm" :disabled="loading || query.cursors.length === 1" @click="movePage(false)">{{ t('author.articleLibraryResults.previous.articles') }}</FsusButton>
    <FsusButton variant="ghost" size="sm" :disabled="loading || !page?.nextId" @click="movePage(true)">{{ t('author.articleLibraryResults.next.articles') }}</FsusButton>
  </div>
</template>

<style scoped>
.library-filter { display: grid; gap: var(--fsus-space-3); padding-block-end: var(--fsus-space-3); border-block-end: 1px solid var(--fsus-color-border-lighter); }
.library-field { display: grid; gap: var(--fsus-space-1); min-inline-size: 0; }
.library-field label, .library-field__label { font-size: var(--fsus-typography-caption-md-size); font-weight: 500; color: var(--fsus-color-text-muted); }
.library-select { appearance: none; inline-size: 100%; min-block-size: var(--fsus-control-height, 2.25rem); padding-inline: var(--fsus-space-3) 2rem; border: 1px solid var(--fsus-color-border-subtle); border-radius: var(--fsus-radius-control); background-color: var(--fsus-color-surface-base); background-image: url("data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 16 16' fill='none' stroke='%2371717A' stroke-width='1.5' stroke-linecap='round' stroke-linejoin='round'%3E%3Cpath d='M4 6l4 4 4-4'/%3E%3C/svg%3E"); background-repeat: no-repeat; background-position: right .625rem center; background-size: .875rem; color: var(--fsus-color-text-primary); font: inherit; font-size: var(--fsus-typography-body-md-size); cursor: pointer; transition: border-color var(--fsus-motion-control-fast) var(--fsus-motion-standard); }
.library-select:hover { border-color: var(--fsus-color-text-decorative); }
.library-select:focus-visible { outline: 2px solid var(--fsus-color-action-primary); outline-offset: -1px; }
.library-filter__actions { display: flex; justify-content: flex-end; }
.library-status, .library-error { margin: var(--fsus-space-3) 0 0; font-size: var(--fsus-typography-caption-md-size); line-height: 1.5; color: var(--fsus-color-text-muted); }
.library-error { color: var(--fsus-color-status-danger); }
.library-retry { margin-block-start: var(--fsus-space-2); }
.library-results { display: grid; gap: 2px; list-style: none; padding: 0; margin: var(--fsus-space-3) 0 0; }
.library-results button { display: grid; gap: 2px; inline-size: 100%; padding: var(--fsus-space-2) var(--fsus-space-2); border: 1px solid transparent; border-radius: var(--fsus-radius-control); color: var(--fsus-color-text-primary); background: transparent; font: inherit; font-size: var(--fsus-typography-body-md-size); line-height: 1.4; text-align: start; cursor: pointer; transition: background-color var(--fsus-motion-control-fast) var(--fsus-motion-standard), border-color var(--fsus-motion-control-fast) var(--fsus-motion-standard); }
.library-results button:hover:not(:disabled) { background: var(--fsus-color-fill-light); }
.library-results button[aria-current="true"] { border-color: var(--fsus-color-action-primary); background: var(--fsus-state-selected-bg); }
.library-results button:focus-visible { outline: 2px solid var(--fsus-color-action-primary); outline-offset: -2px; }
.library-results span { overflow-wrap: anywhere; font-weight: 500; }
.library-results small { color: var(--fsus-color-text-muted); font-size: var(--fsus-typography-caption-sm-size); }
.library-pages { display: flex; flex-wrap: wrap; justify-content: space-between; gap: var(--fsus-space-2); margin-block-start: var(--fsus-space-3); padding-block-start: var(--fsus-space-2); border-block-start: 1px solid var(--fsus-color-border-lighter); }
</style>
