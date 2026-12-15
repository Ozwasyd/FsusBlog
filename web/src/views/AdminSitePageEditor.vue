<script setup lang="ts">
import type { HTMLAttributes, InputHTMLAttributes } from 'vue'
import '@ozwasyd/fsusui/styles/markdown.css'
import { FsusMarkdownRenderer } from '@ozwasyd/fsusui/markdown'
import { siteLocale, t, type MessageKey } from '../siteLocale'
import { computed, onMounted, onScopeDispose, ref, shallowRef, watch } from 'vue'
import {
  FsusAlert, FsusButton, FsusCheckbox, FsusFormSection, FsusInlineActions, FsusInput,
  FsusSegmentedControl, FsusSkeleton, FsusTag, type FsusSegmentOption,
} from '@ozwasyd/fsusui'
import { ApiError } from '../../contracts/aeds'
import { publishAdminSitePage, readSitePageRevision, sitePageUtf8ByteLength } from '../../contracts/admin-site-pages'
import type { SitePageSlug } from '../../contracts/site-pages'
import { WireLimits } from '../../contracts/wire-constants.generated'
import { useMediaQuery } from '../delayedBusy'
import { isAdminSessionLost } from './adminSessionClear'

type ViewMode = 'split' | 'edit' | 'preview'

const props = defineProps<{
  slug: SitePageSlug
  title: string
  configured: boolean
  publicHref: string
  sessionSignal: AbortSignal
}>()

const emit = defineEmits<{
  'session-lost': [error: unknown]
  published: []
  close: []
}>()

const nativeMarkdown = Boolean(import.meta.env.FSUS_MARKDOWN_NATIVE)
const lifetime = new AbortController()
const signal = AbortSignal.any([lifetime.signal, props.sessionSignal])

const page = shallowRef<Awaited<ReturnType<typeof readSitePageRevision>>>()
const markdown = ref('')
const previewMarkdown = ref('')
let previewTimer: ReturnType<typeof setTimeout> | undefined
const confirmed = ref(false)
const busy = ref(false)
const stale = ref(false)
const error = ref<MessageKey | ''>('')
const updated = ref(false)

const narrowViewport = useMediaQuery('(max-width: 860px)')
const selectedMode = ref<ViewMode>(narrowViewport.value ? 'edit' : 'split')
const effectiveMode = computed<ViewMode>(() => (narrowViewport.value && selectedMode.value === 'split' ? 'edit' : selectedMode.value))
const viewModeOptions = computed<FsusSegmentOption[]>(() => [
  ...(narrowViewport.value ? [] : [{ value: 'split', label: t('admin.sitePages.modeSplit') }]),
  { value: 'edit', label: t('admin.sitePages.modeEdit') },
  { value: 'preview', label: t('admin.sitePages.modePreview') },
])

// Single-pass zero-allocation UTF-8 byte counter (eliminates 2x full TextEncoder + TextDecoder per keystroke!)
const strictByteLength = computed(() => sitePageUtf8ByteLength(markdown.value))
const byteLength = computed(() => strictByteLength.value >= 0 ? strictByteLength.value : markdown.value.length)
const valid = computed(() =>
  markdown.value.length <= WireLimits.PageContentChars &&
  strictByteLength.value >= 0 &&
  strictByteLength.value <= WireLimits.PageContentBytes)
const dirty = computed(() => Boolean(page.value) && markdown.value !== page.value!.markdown)
const canPublish = computed(() => Boolean(page.value) && !busy.value && !stale.value && valid.value && dirty.value && confirmed.value)

function syncPreviewNow() {
  if (previewTimer !== undefined) {
    clearTimeout(previewTimer)
    previewTimer = undefined
  }
  previewMarkdown.value = markdown.value
}

watch(markdown, value => {
  if (effectiveMode.value === 'edit') return
  if (previewTimer !== undefined) clearTimeout(previewTimer)
  previewTimer = setTimeout(() => {
    previewTimer = undefined
    previewMarkdown.value = value
  }, 150)
})

watch(effectiveMode, mode => {
  if (mode !== 'edit') syncPreviewNow()
})

const revisionTagType = computed(() => (page.value && page.value.revision> 0n ? 'success' : 'info'))
const revisionLabel = computed(() => {
  if (!page.value) return ''
  if (page.value.revision> 0n) return t('admin.sitePages.publishedRev', { revision: page.value.revision.toString() })
  return props.configured ? t('admin.sitePages.baselineRev') : t('admin.sitePages.newRev')
})

const canInsertTemplate = computed(() =>
  Boolean(page.value) && page.value!.revision === 0n && !props.configured && markdown.value.trim().length === 0)

function formatBytes(bytes: number): string {
  if (bytes < 1024) return `${bytes} B`
  return `${(bytes / 1024).toFixed(1)} KB`
}

const byteBudgetLabel = computed(() =>
  t('admin.sitePages.bytesBudget', {
    used: formatBytes(byteLength.value),
    limit: `${Math.round(WireLimits.PageContentBytes / 1024)} KB`,
  }))
const editorInputAttrs = computed(() => ({
  'aria-invalid': valid.value ? 'false' : 'true',
  'aria-describedby': !valid.value ? `site-page-size-error-${props.slug}` : undefined,
}) satisfies InputHTMLAttributes)

const starterTemplates: Record<'zh-CN' | 'en', Record<SitePageSlug, string>> = {
  'zh-CN': {
    about: '这里介绍站点的写作主题、作者背景与联系方式。\n\n## 内容方向\n\n- 长期记录技术实践与阅读笔记\n- 坚持原创与可验证发布\n\n## 联系与反馈\n\n欢迎通过站点页脚邮箱或站内信与我们交流。\n',
    privacy: '本站遵循最小化收集原则，不使用第三方广告追踪脚本。\n\n## 我们处理的数据\n\n- **阅读访问**：无需登录即可浏览全部公开文章，站点仅保留匿名聚合指标。\n- **账户与通行密钥**：读者账户仅保存登录与安全校验所需的最小凭据信息。\n- **评论与站内信**：仅用于展示互动内容及必要的反垃圾防护。\n\n## 您的权利\n\n您可以随时联系站点运营方咨询或请求处理您的公开互动记录。\n',
    guidelines: '欢迎理性、友善的交流与讨论。参与评论和互动时请遵守以下约定：\n\n## 社区准则\n\n1. **尊重他人**：就事论事，不进行人身攻击、骚扰或恶意灌水。\n2. **尊重版权**：引用他人作品请注明出处与授权许可。\n3. **安全合规**：不发布违法违规内容、钓鱼链接或未经授权的隐私信息。\n',
    copyright: '除特别注明外，本站原创文章均保留作者署名权，并依据页脚或文末标注的许可协议对外授权。\n\n## 转载与引用\n\n- 合理引用请保留原文标题、作者署名与原始链接。\n- 商业用途或全文转载前，请先通过公开联系邮箱取得授权。\n',
  },
  en: {
    about: 'Introduce the publication, editorial focus, and how readers can reach you.\n\n## Focus\n\n- Long-form notes, engineering essays, and reading journals\n- Verifiable, privacy-respecting publishing\n\n## Contact\n\nReach out via the public contact email listed in the site footer.\n',
    privacy: 'This site follows a data-minimization approach and does not load third-party ad trackers.\n\n## Information We Process\n\n- **Reading**: Public articles require no account; traffic metrics remain aggregate and tracker-free.\n- **Accounts & Passkeys**: Only minimal credentials required for Passkey authentication and session security are stored.\n- **Comments & Messages**: Processed solely to display reader discussions and prevent automated abuse.\n',
    guidelines: 'Thoughtful, constructive discussion is always welcome:\n\n## Community Standards\n\n1. **Be respectful**: Focus on ideas rather than personal attacks or spam.\n2. **Credit sources**: Attribute quoted work and follow stated content licenses.\n3. **Stay safe**: Do not post unlawful material, phishing links, or private personal data.\n',
    copyright: 'Unless explicitly noted otherwise, original articles on this site are licensed under the terms displayed in the site footer or article metadata.\n\n## Attribution & Reuse\n\n- Include the article title, author attribution, and canonical URL when quoting.\n- Contact the site operator before commercial reuse or full republication.\n',
  },
}

function insertStarterTemplate() {
  const locale = siteLocale.value === 'en' ? 'en' : 'zh-CN'
  markdown.value = starterTemplates[locale][props.slug]
  syncPreviewNow()
  confirmed.value = false
  updated.value = false
}

function discardChanges() {
  if (!page.value) return
  markdown.value = page.value.markdown
  syncPreviewNow()
  confirmed.value = false
  error.value = ''
}

function setMode(value: string | number | boolean | undefined) {
  if (value === 'split' || value === 'edit' || value === 'preview') selectedMode.value = value
}

async function load() {
  await run(async () => {
    const revision = await readSitePageRevision(props.slug, signal)
    if (signal.aborted) return
    page.value = revision
    markdown.value = revision.markdown
    syncPreviewNow()
    stale.value = false
    updated.value = false
  })
}

async function publish() {
  if (!canPublish.value || !page.value) return
  const { revision, digest } = page.value
  const content = markdown.value
  await run(async () => {
    await publishAdminSitePage({ slug: props.slug, expectedRevision: revision, expectedDigest: digest, markdown: content }, signal)
    if (signal.aborted) return
    updated.value = true
    emit('published')
    // A new read is needed before the next change. Preserve the text if that read fails.
    stale.value = true
    const next = await readSitePageRevision(props.slug, signal)
    if (signal.aborted) return
    page.value = next
    markdown.value = next.markdown
    syncPreviewNow()
    stale.value = false
  })
}

async function run(action: () => Promise<void>) {
  if (busy.value || signal.aborted) return
  error.value = ''
  confirmed.value = false
  busy.value = true
  try {
    await action()
  } catch (cause) {
    if (signal.aborted) return
    if (isAdminSessionLost(cause)) {
      emit('session-lost', cause)
    } else if (cause instanceof ApiError && cause.status === 409) {
      stale.value = true
      updated.value = false
      error.value = 'admin.sitePageConflict'
    } else if (cause instanceof Error && cause.name === 'NotAllowedError') {
      error.value = 'admin.passkeyCanceled'
    } else {
      error.value = 'admin.sitePageRequestFailed'
    }
  } finally {
    busy.value = false
  }
}

onMounted(() => { void load() })
onScopeDispose(() => {
  if (previewTimer !== undefined) clearTimeout(previewTimer)
  lifetime.abort()
})
</script>

<template>
  <section class="site-page-editor" :aria-label="t('admin.editPageContent', { slug })" :aria-busy="busy">
    <FsusFormSection v-bind="({ 'data-fsus-density': 'compact' }) as HTMLAttributes">
      <FsusAlert v-if="error" :title="t(error)" tone="danger" :closable="false" show-icon />
      <FsusAlert v-if="updated" :title="t('admin.pagePublished', { slug })" tone="success" :closable="false" show-icon>
        <a class="site-page-published-link" :href="publicHref" target="_blank" rel="noopener noreferrer">{{ t('admin.sitePages.openPublic') }} /{{ slug }} ↗</a>
      </FsusAlert>
      <FsusSkeleton v-if="busy && !page" :rows="5" />

      <template v-if="page">
        <div class="site-page-editor-bar">
          <div class="site-page-editor-meta">
            <strong class="site-page-editor-title">{{ title }}</strong>
            <code class="site-page-editor-slug">/{{ slug }}</code>
            <FsusTag size="sm" :tone="revisionTagType">{{ revisionLabel }}</FsusTag>
            <span class="site-page-budget" :class="{ 'site-page-budget--over': !valid }">{{ byteBudgetLabel }}</span>
            <FsusButton v-if="canInsertTemplate" variant="ghost" size="sm" :disabled="busy" @click="insertStarterTemplate">{{ t('admin.sitePages.insertTemplate') }}</FsusButton>
          </div>
          <FsusSegmentedControl
            :model-value="effectiveMode"
            :options="viewModeOptions"
            v-bind="({ 'aria-label': t('admin.sitePages.viewMode') }) as HTMLAttributes"
            @update:model-value="setMode"
          />
        </div>

        <div class="site-page-workspace" :class="{ 'site-page-workspace--split': effectiveMode === 'split' }">
          <div v-show="effectiveMode !== 'preview'" class="site-page-pane">
            <label :for="`site-page-editor-${slug}`" class="site-page-pane-label">{{ t('admin.pageMarkdownEditor', { slug }) }}</label>
            <FsusInput :id="`site-page-editor-${slug}`" :model-value="markdown" class="site-page-textarea"
              type="textarea" :rows="12" :placeholder="t('admin.sitePages.placeholder')" :maxlength="WireLimits.PageContentChars"
              :invalid="!valid" :disabled="busy" v-bind="editorInputAttrs"
              @update:model-value="value => { markdown = String(value); confirmed = false; updated = false }" />
          </div>

          <div v-if="effectiveMode !== 'edit'" class="site-page-pane">
            <span class="site-page-pane-label">{{ t('admin.sitePages.previewLabel') }}</span>
            <div class="site-page-preview-surface blog-markdown">
              <p v-if="previewMarkdown.trim().length === 0" class="site-page-preview-empty">{{ t('admin.sitePages.previewEmpty') }}</p>
              <FsusMarkdownRenderer v-else-if="nativeMarkdown" :content="previewMarkdown" mode="preview" />
              <pre v-else class="site-page-preview-fallback">{{ previewMarkdown }}</pre>
            </div>
          </div>
        </div>

        <FsusAlert v-if="!valid" v-bind="({ id: `site-page-size-error-${slug}` }) as HTMLAttributes" :title="t('admin.markdownTooLarge')" tone="warning" :closable="false" show-icon />

        <div class="site-page-commit">
          <div v-if="dirty" class="site-page-dirty-row"><FsusTag size="sm" tone="warning">{{ t('admin.siteConfig.unsaved') }}</FsusTag></div>
          <FsusCheckbox v-if="!stale" :model-value="confirmed" :disabled="busy" @update:model-value="confirmed = $event === true">
            {{ t('admin.replacePublicPage', { slug }) }}
          </FsusCheckbox>
          <FsusInlineActions>
            <FsusButton v-if="!stale" variant="primary" :loading="busy" :disabled="!canPublish" @click="publish">{{ t('admin.publishPasskey') }}</FsusButton>
            <FsusButton v-if="dirty && !stale" :disabled="busy" @click="discardChanges">{{ t('admin.sitePages.discard') }}</FsusButton>
            <FsusButton v-if="stale" :loading="busy" @click="load">{{ t('admin.reloadPublished') }}</FsusButton>
            <FsusButton :disabled="busy" @click="emit('close')">{{ t('admin.closeEditor') }}</FsusButton>
          </FsusInlineActions>
        </div>
      </template>

      <FsusInlineActions v-else-if="!busy">
        <FsusButton @click="load">{{ t('admin.reloadPublished') }}</FsusButton>
        <FsusButton @click="emit('close')">{{ t('admin.closeEditor') }}</FsusButton>
      </FsusInlineActions>
    </FsusFormSection>
  </section>
</template>

<style scoped lang="scss">
@use '../admin-surface' as surface;

.site-page-editor { @include surface.data-region; margin-block: var(--fsus-space-3) var(--fsus-space-1); }
.site-page-published-link { display: inline-block; margin-block-start: var(--fsus-space-1); font-size: var(--fsus-typography-caption-md-size); color: var(--fsus-color-action-primary); text-decoration: none; }
.site-page-published-link:hover, .site-page-published-link:focus-visible { text-decoration: underline; }
.site-page-editor-bar { display: flex; flex-wrap: wrap; align-items: center; justify-content: space-between; gap: var(--fsus-space-2) var(--fsus-space-3); }
.site-page-editor-meta { display: flex; flex-wrap: wrap; align-items: center; gap: var(--fsus-space-2) var(--fsus-space-3); }
.site-page-editor-title { font-size: var(--fsus-typography-body-md-size); font-weight: var(--fsus-typography-weight-medium); color: var(--fsus-color-text-primary); }
.site-page-editor-slug { font-size: var(--fsus-typography-caption-sm-size); color: var(--fsus-color-text-quiet); }
.site-page-budget { font-size: var(--fsus-typography-caption-sm-size); font-variant-numeric: tabular-nums; color: var(--fsus-color-text-quiet); }
.site-page-budget--over { color: var(--fsus-status-danger); font-weight: var(--fsus-typography-weight-medium); }
.site-page-workspace { display: grid; grid-template-columns: minmax(0, 1fr); gap: var(--fsus-space-4); }
.site-page-workspace--split { grid-template-columns: repeat(2, minmax(0, 1fr)); align-items: stretch; }
.site-page-pane { display: flex; flex-direction: column; gap: var(--fsus-space-2); min-inline-size: 0; }
.site-page-pane-label { @include surface.field-label; }
.site-page-textarea { flex: 1; }
.site-page-preview-surface { flex: 1; min-block-size: 17.5rem; max-block-size: 34rem; overflow: auto; padding: var(--fsus-space-3) var(--fsus-space-4); border: 1px solid var(--fsus-color-border-subtle); border-radius: var(--fsus-radius-control); background: var(--fsus-color-surface-base); }
.site-page-preview-empty { margin: 0; font-size: var(--fsus-typography-caption-md-size); color: var(--fsus-color-text-muted); }
.site-page-preview-fallback { margin: 0; white-space: pre-wrap; overflow-wrap: anywhere; font-size: var(--fsus-typography-caption-md-size); line-height: 1.55; }
.site-page-commit { display: grid; gap: var(--fsus-space-3); padding-block-start: var(--fsus-space-3); border-block-start: 1px solid var(--fsus-color-border-lighter); }
.site-page-dirty-row { display: flex; align-items: center; }
</style>
