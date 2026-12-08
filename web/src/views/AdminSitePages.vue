<script setup lang="ts">
import '@ozwasyd/fsusui/styles/markdown.css'
import { FsusMarkdownRenderer } from '@ozwasyd/fsusui/markdown'
import { t, type MessageKey } from '../siteLocale'
import type { HTMLAttributes } from 'vue'
import { computed, onMounted, ref, shallowRef } from 'vue'
import {
  FsusAlert, FsusButton, FsusInlineActions, FsusResourceList, FsusResourceListItem,
  FsusSegmentedControl, FsusSettingsSection, FsusSkeleton, FsusTag, type FsusSegmentOption,
} from '@ozwasyd/fsusui'
import { ApiError } from '../../contracts/aeds'
import { readAdminSitePage, readAdminSitePages } from '../../contracts/admin-site-pages'
import type { SitePageSlug } from '../../contracts/site-pages'
import AdminSitePageEditor from './AdminSitePageEditor.vue'
import { useDelayedBusy } from '../delayedBusy'
import { isAdminSessionLost, useAdminRequests } from './adminSessionClear'

const props = defineProps<{ sessionSignal: AbortSignal }>()
const emit = defineEmits<{ 'session-lost': [error: unknown] }>()
const nativeMarkdown = Boolean(import.meta.env.FSUS_MARKDOWN_NATIVE)

const pages = shallowRef<Awaited<ReturnType<typeof readAdminSitePages>>>()
const selected = shallowRef<Awaited<ReturnType<typeof readAdminSitePage>>>()
const readOnlyMode = ref<'source' | 'preview'>('source')
const editor = ref<SitePageSlug>()
const busy = ref(false)
const refreshLoading = useDelayedBusy(() => busy.value)
const readingSlug = ref<SitePageSlug>()
const error = ref<MessageKey | ''>('')

const readOnlyModeOptions = computed<FsusSegmentOption[]>(() => [
  { value: 'source', label: t('admin.sitePages.modeSource') },
  { value: 'preview', label: t('admin.sitePages.modePreview') },
])
const sectionDescription = computed(() =>
  pages.value ? t(pages.value.editor ? 'admin.sitePages.editorDesc' : 'admin.sitePages.readOnlyDesc') : '')
const publicHref = (slug: SitePageSlug) => `/${slug}`
const pageTitle = (slug: SitePageSlug) => t(`policy.${slug}` as MessageKey)

function clear() {
  pages.value = undefined
  selected.value = undefined
  editor.value = undefined
  busy.value = false
  readingSlug.value = undefined
  error.value = ''
}

const requests = useAdminRequests(() => props.sessionSignal, clear)

async function readOverview(force = true) {
  if (props.sessionSignal.aborted || (!force && busy.value)) return
  const req = requests.start()
  error.value = ''
  busy.value = true
  try {
    const overview = await readAdminSitePages(req.signal)
    if (req.signal.aborted) return
    pages.value = overview
    if (!overview.editor) editor.value = undefined
    if (selected.value && !overview.pages.some(item => item.slug === selected.value?.slug && item.configured)) {
      selected.value = undefined
    }
  } catch (cause) {
    if (req.signal.aborted) return
    if (isAdminSessionLost(cause)) emit('session-lost', cause)
    else if (force || !(cause instanceof ApiError && cause.status === 403)) error.value = 'admin.sitePageLoadFailed'
  } finally {
    if (req.finish()) busy.value = false
  }
}

async function toggleReadOnlyView(slug: SitePageSlug) {
  if (selected.value?.slug === slug) { selected.value = undefined; return }
  if (props.sessionSignal.aborted) return
  const req = requests.start()
  error.value = ''
  readingSlug.value = slug
  try {
    const page = await readAdminSitePage(slug, req.signal)
    if (!req.signal.aborted) {
      selected.value = page
      readOnlyMode.value = 'source'
    }
  } catch (cause) {
    if (req.signal.aborted) return
    if (isAdminSessionLost(cause)) emit('session-lost', cause)
    else error.value = 'admin.sitePageLoadFailed'
  } finally {
    if (req.finish()) readingSlug.value = undefined
  }
}

function toggleEditor(slug: SitePageSlug) {
  selected.value = undefined
  editor.value = editor.value === slug ? undefined : slug
}

function markPublished(slug: SitePageSlug) {
  const current = pages.value
  if (!current) return
  pages.value = { ...current, pages: current.pages.map(item => item.slug === slug ? { ...item, configured: true } : item) }
}

onMounted(() => { void readOverview(false) })
</script>

<template>
  <FsusSettingsSection
    class="admin-site-pages"
    :title="t('admin.sitePages')"
    :description="sectionDescription"
    v-bind="({ 'data-fsus-density': 'compact' }) as HTMLAttributes"
  >
    <template #actions>
      <FsusButton :loading="refreshLoading" @click="readOverview(true)">{{ t('admin.sitePages.refresh') }}</FsusButton>
    </template>

    <FsusAlert v-if="error" :title="t(error)" :closable="false" tone="danger" show-icon />

    <div v-if="busy && !pages" class="site-pages-loading" role="status">
      <p>{{ t('admin.sitePages.loading') }}</p>
      <FsusSkeleton :rows="4" />
    </div>

    <FsusResourceList v-else-if="pages" class="site-pages-list" v-bind="{ 'data-fsus-density': 'compact' }">
      <FsusResourceListItem v-for="page in pages.pages" :key="page.slug" :title="pageTitle(page.slug)">
        <div class="site-page-row-meta">
          <FsusTag size="sm" :tone="page.configured ? 'success' : 'info'">{{ page.configured ? t('admin.configured') : t('admin.unconfigured') }}</FsusTag>
          <span class="site-page-meta">
            <code>/{{ page.slug }}</code>
            <a v-if="page.configured" class="site-page-public-link" :href="publicHref(page.slug)" target="_blank" rel="noopener noreferrer">{{ t('admin.sitePages.openPublic') }} ↗</a>
          </span>
        </div>
        <template #actions>
          <FsusInlineActions>
            <FsusButton v-if="pages.editor" :variant="!page.configured && editor !== page.slug ? 'link' : 'ghost'" :disabled="busy"
             v-bind="{ 'aria-label': editor === page.slug ? t('admin.closeEditor') : t('admin.editPageContent', { slug: page.slug }), 'aria-expanded': editor === page.slug }"
              @click="toggleEditor(page.slug)">
              {{ editor === page.slug ? t('admin.sitePages.close') : page.configured ? t('admin.inventory.edit') : t('admin.sitePages.create') }}
            </FsusButton>
            <FsusButton v-else-if="page.configured" :loading="readingSlug === page.slug" :disabled="busy" variant="ghost"
             v-bind="{ 'aria-label': selected?.slug === page.slug ? t('admin.sitePages.close') : t('admin.viewPageContent', { slug: page.slug }), 'aria-expanded': selected?.slug === page.slug }"
              @click="toggleReadOnlyView(page.slug)">
              {{ selected?.slug === page.slug ? t('admin.sitePages.close') : t('admin.sitePages.view') }}
            </FsusButton>
            <span v-else class="site-page-readonly-note">{{ t('admin.sitePages.readOnlyUnconfigured') }}</span>
          </FsusInlineActions>
        </template>
      </FsusResourceListItem>
    </FsusResourceList>

    <div v-if="pages && !pages.editor && selected" class="site-page-readonly-panel">
      <div class="site-page-readonly-bar">
        <div class="site-page-readonly-heading">
          <strong>{{ pageTitle(selected.slug) }}</strong>
          <code>/{{ selected.slug }}</code>
        </div>
        <div class="site-page-readonly-controls">
          <FsusSegmentedControl
            v-if="nativeMarkdown"
            :model-value="readOnlyMode"
            :options="readOnlyModeOptions"
            v-bind="({ 'aria-label': t('admin.sitePages.viewMode') }) as HTMLAttributes"
            @update:model-value="value => readOnlyMode = value === 'preview' ? 'preview' : 'source'"
          />
          <FsusButton variant="ghost" size="sm" @click="selected = undefined">{{ t('admin.sitePages.close') }}</FsusButton>
        </div>
      </div>
      <div v-if="nativeMarkdown && readOnlyMode === 'preview'" class="site-page-readonly-rendered blog-markdown">
        <FsusMarkdownRenderer :content="selected.markdown" mode="preview" />
      </div>
      <pre v-else class="site-page-preview" tabindex="0" :aria-label="t('admin.pageMarkdown', { slug: selected.slug })">{{ selected.markdown }}</pre>
    </div>

    <AdminSitePageEditor v-if="pages?.editor && editor" :key="editor" :slug="editor" :title="pageTitle(editor)"
      :configured="pages.pages.some(item => item.slug === editor && item.configured)" :public-href="publicHref(editor)"
      :session-signal="sessionSignal" @session-lost="emit('session-lost', $event)" @published="markPublished(editor)" @close="editor = undefined" />
  </FsusSettingsSection>
</template>

<style scoped lang="scss">
@use '../admin-surface' as surface;

.site-pages-loading { @include surface.loading-stack; }
.site-page-row-meta { display: flex; flex-wrap: wrap; align-items: center; gap: var(--fsus-space-2) var(--fsus-space-3); margin-block-start: var(--fsus-space-1); }
.site-page-meta { display: inline-flex; flex-wrap: wrap; align-items: center; gap: var(--fsus-space-1) var(--fsus-space-3); }
.site-page-public-link { font-size: var(--fsus-typography-caption-sm-size); color: var(--fsus-color-text-quiet); text-decoration: none; }
.site-page-public-link:hover, .site-page-public-link:focus-visible { color: var(--fsus-color-action-primary); text-decoration: underline; }
.site-page-readonly-note { font-size: var(--fsus-typography-caption-sm-size); color: var(--fsus-color-text-muted); }
.site-page-readonly-panel { @include surface.data-region; margin-block: var(--fsus-space-3) var(--fsus-space-1); }
.site-page-readonly-bar { display: flex; flex-wrap: wrap; align-items: center; justify-content: space-between; gap: var(--fsus-space-2) var(--fsus-space-3); }
.site-page-readonly-heading, .site-page-readonly-controls { display: inline-flex; flex-wrap: wrap; align-items: center; gap: var(--fsus-space-2); }
.site-page-readonly-heading code { font-size: var(--fsus-typography-caption-sm-size); color: var(--fsus-color-text-quiet); }
.site-page-readonly-rendered { padding: var(--fsus-space-1) 0; max-block-size: 24rem; overflow: auto; }
.site-page-preview { margin: 0; padding: var(--fsus-space-3); border: 1px solid var(--fsus-color-border-lighter); border-radius: var(--fsus-radius-control); background: var(--fsus-color-fill-light); color: var(--fsus-color-text-primary); font-size: var(--fsus-typography-caption-md-size); line-height: 1.55; white-space: pre-wrap; overflow-wrap: anywhere; max-block-size: 22rem; overflow: auto; }
</style>
