<script setup lang="ts">
import { t, type MessageKey } from '../siteLocale'
import { computed, defineAsyncComponent, onScopeDispose, shallowRef, ref, watch } from 'vue'
import { RouterLink, useRoute, useRouter, type LocationQueryRaw } from 'vue-router'
import { FsusAlert, FsusButton, FsusInput, FsusLink } from '@ozwasyd/fsusui'
import {
  api, ApiError, sliceSnippetHighlights,
  type ArticleCard, type PublicSearchResultItem, type PublicSearchTotalRelationKind,
} from '../../contracts/client'
import type { PopularArticle } from '../../contracts/article-hot'
import {
  normalizeLocalSearchQuery, normalizePublicSearchSort, type PublicSearchSort,
} from '../../contracts/local-search-wire.ts'
import type { TaxonomyKind, TaxonomyMetadata } from '../../contracts/taxonomy-client'
import { pageNumber, readInitialListing, readInitialTaxonomy } from '../publicEntry'
import { formatLocalIsoDate, toUtcIsoString } from '../dateFormatCache'
import type { createLocalSearch } from '../localSearch'
import { useMediaQuery } from '../delayedBusy'
import { loadPublicHotArticles } from '../publicHotArticles'
import { readPublicSearchMode, runBoundedServerSearch } from '../serverSearch'
import { siteTitle } from '../siteBrand'
import { WireLimits } from '../../contracts/wire-constants.generated.ts'

const ArchiveTimeline = defineAsyncComponent(() => import('../components/ArchiveTimeline.vue'))

const route = useRoute()
const router = useRouter()
const searchSort = computed<PublicSearchSort>(() => normalizePublicSearchSort(route.query.sort))
function searchRouteQuery(
  text: string,
  sort: PublicSearchSort = searchSort.value,
  targetPage?: number,
  targetCursor?: string,
) {
  const next: Record<string, string | number> = {}
  if (text) next.q = text
  if (sort !== 'relevance') next.sort = sort
  if (targetPage !== undefined && targetPage > 1) next.page = targetPage
  if (targetCursor) next.cursor = targetCursor
  return next
}
function search() {
  if (searchTooLong.value) return
  const text = input.value.trim()
  void router.push({ name: 'search', query: text ? searchRouteQuery(text) : {} })
}
const isSearch = computed(() => route.name === 'search')
const isHome = computed(() => route.name === 'home')
const isArchive = computed(() => route.name === 'archive')
const taxonomy = computed<TaxonomyKind | undefined>(() => {
  const name = route.name
  return name === 'category' || name === 'tag' ? name : undefined
})
const taxonomyId = computed(() => Number(route.params.id))
const filter = shallowRef<TaxonomyMetadata>()
const missing = ref(false)
const heading = computed(() => filter.value?.name
  ?? (isSearch.value ? t('page.search') : isHome.value ? t('reading.latestPosts') : taxonomy.value === 'category' ? t('page.category') : taxonomy.value === 'tag' ? t('page.tag') : t('page.archive')))
const query = computed(() => typeof route.query.q === 'string' ? route.query.q.trim() : '')
const page = computed(() => pageNumber(route.query.page))
const cursor = computed(() => typeof route.query.cursor === 'string' && route.query.cursor ? route.query.cursor : undefined)
const nextCursor = ref<string | null>(null)
const searchTotal = ref(0)
const searchTotalRelation = ref<PublicSearchTotalRelationKind>('exact')
const searchPrimaryCount = ref(0)
const searchRelaxedCount = ref(0)
const searchHasMore = ref(false)
const searchUsesCursors = ref(false)
const searchCursorIssue = ref<'expired' | 'generation' | null>(null)
const searchGenerationRestarted = ref(false)
const searchBudgetExceeded = ref(false)
const archiveTotal = ref(0)
const cursorExpired = ref(false)
const previousByCursor = new Map<string, string | undefined>()
let pendingRestartSync: { query: string; sort: PublicSearchSort; reload: number } | null = null
const priorCursor = computed(() => cursor.value && previousByCursor.get(cursor.value))
const input = ref('')
type ListingItem = ArticleCard | PublicSearchResultItem
const articles = shallowRef<ListingItem[]>([])
const loading = ref(true)
const failed = ref(false)
const reload = ref(0)
const pageSize = 10
const maxSearchLength = WireLimits.SearchQueryChars
const searchTooLong = computed(() => normalizeLocalSearchQuery(input.value.trim()) === undefined)
const searchRouteTooLong = computed(() => normalizeLocalSearchQuery(query.value) === undefined)
const searchPageOutOfRange = computed(() => isSearch.value && !searchUsesCursors.value && searchTotal.value > 0 &&
  (page.value - 1) * pageSize >= searchTotal.value)
const searchCountText = computed(() => searchTotalRelation.value === 'lowerBound'
  ? t('reading.searchAtLeastMatches', { count: readCount.format(searchTotal.value) })
  : t(searchTotal.value === 1 ? 'reading.searchMatch' : 'reading.searchMatches', { count: readCount.format(searchTotal.value) }))
const searchReady = computed(() => !loading.value && !failed.value && !searchCursorIssue.value &&
  !searchBudgetExceeded.value && !searchRouteTooLong.value && !!query.value)

const pagination = computed(() => {
  const searching = isSearch.value
  const ordinal = page.value
  const nextToken = nextCursor.value
  const cursorBased = !searching || searchUsesCursors.value
  if (searching) {
    if (!searchReady.value || !(ordinal > 1 || (cursorBased ? searchHasMore.value : searchTotal.value > pageSize))) return
  } else if (loading.value || failed.value || cursorExpired.value || missing.value || !nextToken && ordinal <= 1) {
    return
  }

  const links: { direction: 'previous' | 'next'; query: LocationQueryRaw; label: MessageKey }[] = []
  const priorToken = ordinal > 2 ? priorCursor.value : undefined
  const unavailable = searching && !cursorBased && searchPageOutOfRange.value
  if (ordinal > 1 || unavailable) {
    const restart = unavailable || cursorBased && !priorToken
    const previous = restart ? undefined : ordinal - 1
    links.push({
      direction: 'previous',
      query: searching ? searchRouteQuery(query.value, searchSort.value, previous, cursorBased ? priorToken : undefined)
        : priorToken ? { page: previous, cursor: priorToken } : {},
      label: unavailable || (cursorBased && ordinal > 2 && !priorToken) ? 'reading.firstPage' : 'reading.previous',
    })
  }
  if (cursorBased ? nextToken && (!searching || searchHasMore.value) : ordinal * pageSize < searchTotal.value) {
    links.push({
      direction: 'next',
      query: searching ? searchRouteQuery(query.value, searchSort.value, ordinal + 1, cursorBased ? nextToken ?? undefined : undefined)
        : { page: ordinal + 1, cursor: nextToken },
      label: 'reading.next',
    })
  }
  return { label: searching ? 'reading.searchPages' as const : 'reading.articlePages' as const, links }
})

function rememberCursor(next: string | null, previous: string | undefined) {
  if (!next) return
  if (previousByCursor.size >= 100) previousByCursor.clear()
  previousByCursor.set(next, previous)
}

const isSearchHit = (item: ListingItem): item is PublicSearchResultItem => isSearch.value && 'snippetField' in item
const hasSearchTitleHighlight = (item: PublicSearchResultItem) =>
  item.snippetField === 'title' && item.snippet === item.title && item.highlights.length > 0
const hasSearchBodySnippet = (item: PublicSearchResultItem) =>
  item.snippet.length > 0 && item.snippetField !== 'none' && !hasSearchTitleHighlight(item)
const searchHighlightsById = computed(() => {
  const map = new Map<number, { title?: ReturnType<typeof sliceSnippetHighlights>; body?: ReturnType<typeof sliceSnippetHighlights> }>()
  if (!isSearch.value) return map
  for (const item of articles.value) {
    if (!('snippetField' in item)) continue
    if (hasSearchTitleHighlight(item)) {
      map.set(item.id, { title: sliceSnippetHighlights(item.title, item.highlights) })
    } else if (hasSearchBodySnippet(item)) {
      map.set(item.id, { body: sliceSnippetHighlights(item.snippet, item.highlights) })
    }
  }
  return map
})
let localSearchInstance: ReturnType<typeof createLocalSearch> | undefined
let localSearchModule: Promise<typeof import('../localSearch')> | undefined
async function ensureLocalSearch() {
  if (!localSearchInstance) {
    const mod = await (localSearchModule ??= import('../localSearch'))
    localSearchInstance ??= mod.createLocalSearch()
  }
  return localSearchInstance
}
onScopeDispose(() => { localSearchInstance?.dispose() })

const hotEnabled = document.head.querySelector<HTMLMetaElement>('meta[name="fsus-public-hot-articles"]')?.content === '1'
const hotRoute = computed(() => hotEnabled && isHome.value && page.value === 1 && !cursor.value ? route.fullPath : undefined)
const hotArticles = shallowRef<PopularArticle[]>([])
const compactHotViewport = useMediaQuery('(max-width: 37.99rem)')
const visibleHotArticles = computed(() => hotArticles.value.slice(0, compactHotViewport.value ? 3 : 5))
const readCount = new Intl.NumberFormat('en')

watch([isSearch, isHome, taxonomy, taxonomyId, page, cursor, query, searchSort, reload], async ([search, home, kind, categoryOrTagId, ordinal, token, text, sort, reloadCount], _, cleanup) => {
  if (search && ordinal === 1 && token === undefined && pendingRestartSync &&
      pendingRestartSync.query === text && pendingRestartSync.sort === sort && pendingRestartSync.reload === reloadCount) {
    pendingRestartSync = null
    return
  }
  pendingRestartSync = null
  const request = new AbortController()
  cleanup(() => request.abort())
  articles.value = []
  nextCursor.value = null
  searchTotal.value = 0
  searchTotalRelation.value = 'exact'
  searchPrimaryCount.value = 0
  searchRelaxedCount.value = 0
  searchHasMore.value = false
  searchUsesCursors.value = false
  searchCursorIssue.value = null
  searchGenerationRestarted.value = false
  searchBudgetExceeded.value = false
  archiveTotal.value = 0
  filter.value = undefined
  missing.value = false
  cursorExpired.value = false
  failed.value = false
  input.value = text
  if (!search) localSearchInstance?.dispose()
  if (search && (!text || searchRouteTooLong.value)) {
    loading.value = false
    return
  }
  if (!search && ordinal > 1 && !token) {
    cursorExpired.value = true
    loading.value = false
    return
  }
  loading.value = true
  try {
    const currentCursor = ordinal > 1 ? token : undefined
    if (search) {
      const localSearch = readPublicSearchMode() === 'server' ? undefined : await ensureLocalSearch()
      if (request.signal.aborted) return
      const res = await (localSearch
        ? localSearch.search(text, request.signal, ordinal, pageSize, sort, currentCursor)
        : runBoundedServerSearch(text, request.signal, ordinal, pageSize, sort, currentCursor))
      if (!request.signal.aborted) {
        if (res.restartedFromGenerationChange) previousByCursor.clear()
        articles.value = [...res.items]
        nextCursor.value = res.nextCursor
        searchTotal.value = res.total
        searchTotalRelation.value = res.totalRelation
        searchPrimaryCount.value = res.primaryCount
        searchRelaxedCount.value = res.relaxedCount
        searchHasMore.value = res.hasMore
        searchUsesCursors.value = res.usesCursors
        searchGenerationRestarted.value = res.restartedFromGenerationChange === true
        rememberCursor(res.nextCursor, res.restartedFromGenerationChange ? undefined : token)
        if (res.restartedFromGenerationChange && (ordinal > 1 || token !== undefined)) {
          loading.value = false
          pendingRestartSync = { query: text, sort, reload: reloadCount }
          void router.replace({ name: 'search', query: searchRouteQuery(text, sort) })
        }
      }
      return
    }
    let result: Awaited<ReturnType<typeof api.publicList>>
    if (kind) {
      const initial = !token ? await readInitialTaxonomy(kind, categoryOrTagId, ordinal, request.signal) : undefined
      if (request.signal.aborted) return
      if (initial) {
        filter.value = initial.metadata
        document.title = `${initial.metadata.name} · ${siteTitle.value}`
        result = initial.result
      } else {
        const { taxonomyArticles, taxonomyMetadata } = await import('../../contracts/taxonomy-client')
        if (request.signal.aborted) return
        const [metadata, page] = await Promise.all([
          taxonomyMetadata(kind, categoryOrTagId, request.signal),
          taxonomyArticles(kind, categoryOrTagId, ordinal, pageSize, request.signal, currentCursor),
        ])
        if (request.signal.aborted) return
        filter.value = metadata
        document.title = `${metadata.name} · ${siteTitle.value}`
        result = page
      }
    } else {
      const initial = !token ? await readInitialListing(ordinal, home ? 'home' : 'archive', request.signal) : undefined
      if (request.signal.aborted) return
      result = initial ?? await api.publicList(ordinal, pageSize, request.signal, { archive: !home, cursor: currentCursor })
    }
    if (!request.signal.aborted) {
      articles.value = result.items
      nextCursor.value = result.nextCursor
      if (!home && !kind) archiveTotal.value = result.total
      rememberCursor(result.nextCursor, token)
    }
  } catch (error) {
    if (!request.signal.aborted) {
      if (search && error instanceof ApiError) {
        if (error.status === 409 && error.details === 'search_generation_changed') {
          searchCursorIssue.value = 'generation'
        } else if (error.status === 400 && error.details === 'search_cursor_invalid') {
          searchCursorIssue.value = 'expired'
        } else if (error.status === 503 && error.details === 'search_budget_exceeded') {
          searchBudgetExceeded.value = true
        } else {
          failed.value = true
        }
      } else {
        cursorExpired.value = !search && error instanceof ApiError && error.status === 400 && error.details === 'article_cursor_invalid'
        missing.value = kind !== undefined && error instanceof ApiError && error.status === 404
        failed.value = !cursorExpired.value && !missing.value
      }
    }
  } finally {
    if (!request.signal.aborted) loading.value = false
  }
}, { immediate: true })

watch([hotRoute, reload], async ([entry], _, cleanup) => {
  hotArticles.value = []
  if (!entry) return
  const request = new AbortController()
  cleanup(() => request.abort())
  const signal = AbortSignal.any([request.signal, AbortSignal.timeout(3_000)])
  try {
    const items = await loadPublicHotArticles(signal)
    if (!signal.aborted && hotRoute.value === entry) {
      hotArticles.value = items.some(item => item.views > 0) ? items.slice(0, 5) : []
    }
  } catch {
    // The primary article list has its own request and error state.
  }
}, { immediate: true, flush: 'sync' })

const date = (value: number) => formatLocalIsoDate(value)
const dateIso = (value: number) => toUtcIsoString(value)
</script>

<template>
  <section class="reading-column editorial-page">
    <h1 v-if="isHome" class="visually-hidden">{{ heading }}</h1>
    <header v-else-if="isArchive && (loading || cursorExpired || failed)" class="editorial-rule archive-page-header">
      <h1>{{ heading }}</h1>
    </header>
    <h1 v-else-if="!isArchive" class="editorial-rule">{{ missing ? t('reading.notFound', { heading }) : heading }}</h1>
    <p v-if="filter?.description">{{ filter.description }}</p>
    <div v-if="isSearch" role="search">
      <form class="search-form" action="/search" method="GET" @submit.prevent="search">
        <FsusInput class="public-search-field"
          :model-value="input" @update:model-value="value => input = String(value)"
          :placeholder="t('reading.searchPlaceholder')"
          v-bind="{ name: 'q', 'aria-label': t('reading.searchLabel'), autocorrect: 'off', autocapitalize: 'none', spellcheck: 'false', enterkeyhint: 'search' }"
        />
        <input v-if="searchSort !== 'relevance'" type="hidden" name="sort" :value="searchSort">
        <FsusButton variant="primary" native-type="submit" :disabled="searchTooLong">{{ t('page.search') }}</FsusButton>
      </form>
      <div v-if="searchReady && searchTotal > 0" class="search-toolbar">
        <span class="metadata">{{ searchCountText }}</span>
        <nav v-if="searchTotal > 1" class="search-sort" :aria-label="t('reading.searchSort')">
          <RouterLink :to="{ name: 'search', query: searchRouteQuery(query, 'relevance') }" :aria-current="searchSort === 'relevance' ? 'true' : undefined">
            {{ t('reading.searchSortRelevance') }}
          </RouterLink>
          <RouterLink :to="{ name: 'search', query: searchRouteQuery(query, 'latest') }" :aria-current="searchSort === 'latest' ? 'true' : undefined">
            {{ t('reading.searchSortLatest') }}
          </RouterLink>
        </nav>
      </div>
      <p v-if="searchReady && searchGenerationRestarted" class="muted search-relaxed-notice" role="status">
        {{ t('reading.searchGenerationRestarted') }}
      </p>
      <p v-if="searchReady && searchPrimaryCount === 0 && searchRelaxedCount > 0" class="muted search-relaxed-notice" role="status">
        {{ t('reading.searchRelaxedNotice') }}
      </p>
    </div>
    <section v-if="hotRoute && !loading && !failed && visibleHotArticles.length" class="popular-articles" aria-labelledby="popular-articles-heading">
      <h2 id="popular-articles-heading">{{ t('reading.popular') }}</h2>
      <ol role="list">
        <li v-for="(item, index) in visibleHotArticles" :key="item.id">
          <span class="popular-rank" aria-hidden="true">{{ String(index + 1).padStart(2, '0') }}</span>
          <RouterLink :to="{ name: 'article', params: { id: item.id } }" custom v-slot="{ href, navigate }">
            <FsusLink class="popular-article-link" :href="href" underline="never" @click="navigate">
              <span class="popular-article-title">{{ item.title }}</span>
            </FsusLink>
          </RouterLink>
          <span class="popular-views">{{ t(item.views === 1 ? 'reading.verifiedRead' : 'reading.verifiedReads', { count: readCount.format(item.views) }) }}</span>
        </li>
      </ol>
    </section>
    <p v-if="isSearch && (searchTooLong || searchRouteTooLong)" role="status">{{ t('reading.searchLimit', { limit: maxSearchLength }) }}</p>
    <p v-else-if="loading" role="status">{{ t('page.loadingArticles') }}</p>
    <template v-else-if="cursorExpired">
      <p role="status">{{ t('reading.expiredPage') }}</p>
      <RouterLink :to="{ query: {} }">{{ t('reading.firstPage') }}</RouterLink>
    </template>
    <template v-else-if="searchCursorIssue">
      <p role="status">{{ t(searchCursorIssue === 'generation' ? 'reading.searchGenerationChanged' : 'reading.searchCursorExpired') }}</p>
      <RouterLink v-if="page > 1 || cursor" :to="{ name: 'search', query: searchRouteQuery(query, searchSort) }">{{ t('reading.firstPage') }}</RouterLink>
      <FsusButton v-else class="retry" @click="reload++">{{ t('reading.retry') }}</FsusButton>
    </template>
    <template v-else-if="searchBudgetExceeded">
      <FsusAlert :title="t('reading.searchBudgetExceeded')" tone="danger" :closable="false" show-icon />
      <FsusButton class="retry" @click="reload++">{{ t('reading.retry') }}</FsusButton>
    </template>
    <p v-else-if="missing" class="muted"><RouterLink to="/archive">{{ t('reading.browseArchive') }}</RouterLink></p>
    <template v-else-if="failed">
      <FsusAlert :title="t('reading.listFailed')" tone="danger" :closable="false" show-icon />
      <FsusButton class="retry" @click="reload++">{{ t('reading.retry') }}</FsusButton>
    </template>
    <p v-else-if="searchPageOutOfRange" class="muted" role="status">{{ t('reading.searchPageEmpty') }}</p>
    <ArchiveTimeline v-else-if="isArchive" :heading="heading" :items="articles" :total="archiveTotal" />
    <p v-else-if="!articles.length" class="muted">
      {{ t(isSearch ? query ? 'reading.noSearchMatches' : 'reading.searchPrompt' : taxonomy ? 'reading.noTaxonomyArticles' : 'reading.noArticles') }}
    </p>
    <ol v-else :key="isSearch ? 'search' : 'articles'" class="article-list">
      <li v-for="item in articles" :key="item.id">
        <article>
          <h2>
            <RouterLink :to="{ name: 'article', params: { id: item.id } }">
              <template v-if="searchHighlightsById.get(item.id)?.title">
                <template v-for="(seg, idx) in searchHighlightsById.get(item.id)!.title" :key="idx">
                  <mark v-if="seg.highlight" class="search-highlight">{{ seg.text }}</mark>
                  <template v-else>{{ seg.text }}</template>
                </template>
              </template>
              <template v-else>{{ item.title }}</template>
            </RouterLink>
          </h2>
          <div class="article-taxonomy metadata">
            <time v-if="item.publishedAt" :datetime="dateIso(item.publishedAt)">{{ date(item.publishedAt) }}</time>
            <RouterLink v-if="item.category.id > 0" :to="{ name: 'category', params: { id: item.category.id } }">{{ item.category.name }}</RouterLink>
            <RouterLink v-for="tag in item.tags" :key="tag.id" :to="{ name: 'tag', params: { id: tag.id } }">#{{ tag.name }}</RouterLink>
            <span v-if="isSearchHit(item) && item.matchTier === 'relaxed'">{{ t('reading.searchPartialMatch') }}</span>
          </div>
          <p v-if="isSearchHit(item) && searchHighlightsById.get(item.id)?.body" class="search-snippet" :class="{ 'search-snippet--code': item.snippetField === 'code' }">
            <template v-for="(seg, idx) in searchHighlightsById.get(item.id)!.body" :key="idx">
              <mark v-if="seg.highlight" class="search-highlight">{{ seg.text }}</mark>
              <template v-else>{{ seg.text }}</template>
            </template>
          </p>
          <p v-else-if="item.summary">{{ item.summary }}</p>
        </article>
      </li>
    </ol>
    <nav v-if="pagination" :key="pagination.label" :aria-label="t(pagination.label)" class="page-links public-pagination">
      <span aria-current="page">{{ t('reading.pageNumber', { page }) }}</span>
      <div class="public-pagination-controls">
        <RouterLink v-for="link in pagination.links" :key="link.direction" :to="{ query: link.query }" custom v-slot="{ href, navigate }">
          <FsusButton tag="a" v-bind="{ href }" @click="navigate">{{ t(link.label) }}</FsusButton>
        </RouterLink>
      </div>
    </nav>
  </section>
</template>

<style scoped>
.public-search-field { flex: 1; min-inline-size: 0; }
.public-pagination { display: flex; align-items: center; justify-content: space-between; flex-wrap: wrap; gap: .75rem; }
.public-pagination-controls { display: flex; flex-wrap: wrap; gap: .75rem; }
.archive-page-header { padding-block-end: 1.25rem; margin-block-end: 2.75rem; }
.archive-page-header h1 { margin: 0; font-size: clamp(1.625rem, 1.25rem + 1.5vw, 2rem); line-height: 1.25; }
.popular-articles { margin-block: 0 1.25rem; }
.popular-articles h2 { display: flex; align-items: center; gap: 1rem; margin: 0 0 .5rem; color: var(--fsus-color-text-quiet); font-size: .8125rem; font-weight: 500; line-height: 1.5; }
.popular-articles h2::after { content: ''; flex: 1; block-size: 1px; background: var(--fsus-border); }
.popular-articles ol { margin: 0; padding: 0; list-style: none; }
.popular-articles li { display: grid; grid-template-columns: 2rem minmax(0, 1fr) auto; column-gap: 1rem; align-items: baseline; min-block-size: 44px; padding-block: .625rem; border-block-end: 1px solid var(--fsus-color-border-lighter); }
.popular-articles li:last-child { border-block-end-color: var(--fsus-border); }
.popular-rank { color: var(--fsus-color-text-quiet); font-size: .8125rem; font-weight: 500; line-height: 1.5; font-variant-numeric: tabular-nums; transition: color var(--fsus-motion-control-fast) var(--fsus-motion-standard); }
.popular-article-link { color: var(--fsus-ink); font-size: 1rem; font-weight: 500; justify-content: flex-start; justify-self: start; max-inline-size: 100%; margin: 0 -4px; padding: .125rem 4px; line-height: 1.45; text-align: start; overflow-wrap: anywhere; transition: color var(--fsus-motion-control-fast) var(--fsus-motion-standard); }
.popular-article-link:hover, .popular-article-link:focus-visible { color: var(--fsus-scholarly-blue); opacity: 1; }
.popular-article-title { text-decoration-thickness: 1px; text-underline-offset: .25em; }
.popular-article-link:hover .popular-article-title, .popular-article-link:focus-visible .popular-article-title { text-decoration: underline; }
.popular-articles li:has(.popular-article-link:hover) .popular-rank, .popular-articles li:has(.popular-article-link:focus-visible) .popular-rank { color: var(--fsus-scholarly-blue); }
.popular-views { color: var(--fsus-color-text-quiet); font-size: .8125rem; line-height: 1.5; font-variant-numeric: tabular-nums; white-space: nowrap; justify-self: end; }
@media (max-width: 37.99rem) {
  .popular-articles li { grid-template-columns: 1.75rem minmax(0, 1fr); column-gap: .75rem; row-gap: .2rem; padding-block: .75rem; }
  .popular-views { grid-column: 2; justify-self: start; }
}
@media (prefers-reduced-motion: reduce) { .popular-rank, .popular-article-link { transition-duration: 1ms; } }
</style>
