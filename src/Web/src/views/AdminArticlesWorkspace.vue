<script setup lang="ts">
import { computed, defineAsyncComponent, reactive, ref, shallowRef, watch } from 'vue'
import { useRoute } from 'vue-router'
import { FsusAlert, FsusTabs, FsusTabPane } from '@ozwasyd/fsusui'
import { t } from '../siteLocale'
import { currentSession, refreshSession } from '../authorSession'
import { savedViewLink } from '../authoring/savedViewLink'
import AdminArticleInventory from './AdminArticleInventory.vue'
import AdminTaxonomy from './AdminTaxonomy.vue'
import AdminArticleRollback from './AdminArticleRollback.vue'

export type AdminArticleTaxonomyFilter = Readonly<{
  kind: 'category' | 'tag'
  id: number
  name: string
}>

const props = defineProps<{ sessionSignal: AbortSignal; canRollback?: boolean }>()
const emit = defineEmits<{ 'session-lost': [cause: unknown] }>()
const SavedViewPanel = defineAsyncComponent(() => import('../authoring/SavedViewPanel.vue'))
const route = useRoute()
const showSavedView = computed(() => savedViewLink(route.query) !== undefined)
const savedViewAuthorized = ref<boolean>()
const selected = ref<string | number>('articles')
const visited = reactive(new Set<string | number>(['articles']))
watch(selected, value => visited.add(value), { flush: 'sync' })
const keyword = ref('')
const taxonomyFilter = shallowRef<AdminArticleTaxonomyFilter>()
const working = reactive({ articles: false, trash: false, recovery: false })
const locked = computed(() => Object.values(working).some(Boolean))
function selectTab(next: string | number) {
  if (!locked.value) selected.value = next
}

watch(showSavedView, async (show, _, cleanup) => {
  savedViewAuthorized.value = undefined
  if (!show) return
  selected.value = 'articles'
  const request = new AbortController()
  cleanup(() => request.abort())
  const signal = AbortSignal.any([props.sessionSignal, request.signal])
  const authorized = await refreshSession(signal, false).then(() => currentSession.value !== null, () => false)
  if (!signal.aborted) savedViewAuthorized.value = authorized
}, { immediate: true })

function openArticlesByTaxonomy(filter: AdminArticleTaxonomyFilter) {
  taxonomyFilter.value = filter
  selected.value = 'articles'
}
</script>

<template>
  <FsusTabs :model-value="selected" @update:model-value="selectTab" class="admin-article-tabs">
    <FsusTabPane name="articles" :label="t('admin.articles.articles')" :disabled="locked && selected !== 'articles'" />
    <FsusTabPane name="trash" :label="t('admin.articles.trash')" :disabled="locked && selected !== 'trash'" />
    <FsusTabPane name="categories" :label="t('admin.taxonomy.m5')" :disabled="locked && selected !== 'categories'" />
    <FsusTabPane name="tags" :label="t('admin.taxonomy.m6')" :disabled="locked && selected !== 'tags'" />
    <FsusTabPane v-if="canRollback !== false" name="recovery" :label="t('admin.articles.recovery')" :disabled="locked && selected !== 'recovery'" />
  </FsusTabs>
  <section v-if="visited.has('articles')" v-show="selected === 'articles'" role="region" :aria-label="t('admin.articles.articles')" class="admin-article-panel">
      <template v-if="showSavedView">
        <p v-if="savedViewAuthorized === undefined" role="status">{{ t('author.savedViewPanel.loading.saved.views') }}</p>
        <SavedViewPanel v-else-if="savedViewAuthorized" />
        <FsusAlert v-else tone="danger" :closable="false" :title="t('author.savedViewPanel.saved.views.are.temporarily.unavailable')" />
      </template>
      <AdminArticleInventory
        v-else
        v-model:keyword="keyword"
        :taxonomy-filter="taxonomyFilter"
        :session-signal="sessionSignal"
        :active="selected === 'articles'"
        @clear-taxonomy-filter="taxonomyFilter = undefined"
        @busy="working.articles = $event"
        @session-lost="emit('session-lost', $event)"
      />
      </section>
  <section v-if="visited.has('trash')" v-show="selected === 'trash'" role="region" :aria-label="t('admin.articles.trash')" class="admin-article-panel">
      <AdminArticleInventory v-model:keyword="keyword" trash :session-signal="sessionSignal" :active="selected === 'trash'"
        @busy="working.trash = $event" @session-lost="emit('session-lost', $event)" />
      </section>
  <section v-if="visited.has('categories')" v-show="selected === 'categories'" role="region" :aria-label="t('admin.taxonomy.m5')" class="admin-article-panel">
      <AdminTaxonomy
        initial-kind="categories"
        :active="selected === 'categories'"
        @view-articles="openArticlesByTaxonomy"
        @session-lost="emit('session-lost', $event)"
      />
      </section>
  <section v-if="visited.has('tags')" v-show="selected === 'tags'" role="region" :aria-label="t('admin.taxonomy.m6')" class="admin-article-panel">
      <AdminTaxonomy
        initial-kind="tags"
        :active="selected === 'tags'"
        @view-articles="openArticlesByTaxonomy"
        @session-lost="emit('session-lost', $event)"
      />
      </section>
  <section v-if="visited.has('recovery') && canRollback !== false" v-show="selected === 'recovery'" role="region" :aria-label="t('admin.articles.recovery')" class="admin-article-panel">
      <AdminArticleRollback :session-signal="sessionSignal" @busy="working.recovery = $event"
        @session-lost="emit('session-lost', $event)" />
      </section>
</template>

<style scoped>
.admin-article-tabs { min-width: 0; }
</style>
