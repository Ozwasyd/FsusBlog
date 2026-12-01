<script setup lang="ts">
import type { HTMLAttributes } from 'vue'
import { onMounted, reactive, ref, shallowRef } from 'vue'
import {
  FsusAlert, FsusButton, FsusEmptyState, FsusInlineActions, FsusInput,
  FsusKeyValueGrid, FsusKeyValueItem, FsusResourceList, FsusResourceListItem,
  FsusSettingsSection, FsusSkeleton, FsusSwitch, FsusTag,
} from '@ozwasyd/fsusui'
import {
  v3ExtensionsApi,
  type V3ArticlePin, type V3ArticleTemplate, type V3MarkdownPreviewResult, type V3PrepublishResult,
} from '../../../Contracts/v3-extensions'
import { t, type MessageKey } from '../siteLocale'
import { isAdminSessionLost, useAdminRequests } from './adminSessionClear'

const props = defineProps<{ sessionSignal: AbortSignal }>()
const emit = defineEmits<{ 'session-lost': [error: unknown] }>()

const loading = ref(false)
const actionBusy = ref(false)
const error = ref<MessageKey | ''>('')
const notice = ref('')

const templates = shallowRef<readonly V3ArticleTemplate[]>([])
const pins = shallowRef<readonly V3ArticlePin[]>([])

const tplForm = reactive({ id: '', name: '', description: '', titleTemplate: '', bodyTemplate: '', tagsText: '' })
const pinForm = reactive({ articleId: '', pinOrder: '1' })
const checkForm = reactive({ title: '', summary: '', body: '' })
const prepublishResult = shallowRef<V3PrepublishResult | null>(null)
const previewResult = shallowRef<V3MarkdownPreviewResult | null>(null)
const exportArticleId = ref('')
const importForm = reactive({ title: '', summary: '', markdown: '', published: false })
const zipFileInput = ref<HTMLInputElement>()

const requests = useAdminRequests(() => props.sessionSignal, () => {
  templates.value = []
  pins.value = []
})

function handleError(cause: unknown, fallbackKey: MessageKey) {
  if (isAdminSessionLost(cause)) {
    emit('session-lost', cause)
    return
  }
  error.value = fallbackKey
}

async function loadAll() {
  if (props.sessionSignal.aborted) return
  const req = requests.start()
  loading.value = true
  error.value = ''
  try {
    const [tplRes, pinRes] = await Promise.all([
      v3ExtensionsApi.listTemplates(req.signal),
      v3ExtensionsApi.listPins(req.signal),
    ])
    if (!req.isCurrent() || req.signal.aborted) return
    templates.value = tplRes.templates
    pins.value = pinRes.pins
  } catch (cause) {
    if (!req.signal.aborted) handleError(cause, 'admin.v3.loadFailed')
  } finally {
    if (req.finish()) loading.value = false
  }
}

async function runAction(task: (signal: AbortSignal) => Promise<void>, successMsg?: string) {
  if (actionBusy.value || props.sessionSignal.aborted) return
  const signal = requests.signal()
  actionBusy.value = true
  error.value = ''
  notice.value = ''
  try {
    await task(signal)
    if (!signal.aborted && successMsg) notice.value = successMsg
  } catch (cause) {
    if (!signal.aborted) handleError(cause, 'admin.v3.actionFailed')
  } finally {
    actionBusy.value = false
  }
}

async function saveTemplate() {
  if (!tplForm.name.trim()) return
  await runAction(async signal => {
    const tags = tplForm.tagsText.split(',').map(s => s.trim()).filter(Boolean)
    await v3ExtensionsApi.saveTemplate({
      ...(tplForm.id.trim() ? { id: tplForm.id.trim() } : {}),
      name: tplForm.name.trim(),
      description: tplForm.description.trim(),
      titleTemplate: tplForm.titleTemplate,
      bodyTemplate: tplForm.bodyTemplate,
      tags,
    }, signal)
    tplForm.id = ''
    tplForm.name = ''
    tplForm.description = ''
    tplForm.titleTemplate = ''
    tplForm.bodyTemplate = ''
    tplForm.tagsText = ''
    await loadAll()
  }, t('admin.v3.saved'))
}

async function deleteTemplate(id: string) {
  await runAction(async signal => {
    await v3ExtensionsApi.deleteTemplate(id, signal)
    await loadAll()
  }, t('admin.v3.saved'))
}

async function savePin() {
  const aid = Number(pinForm.articleId)
  if (!Number.isInteger(aid) || aid <= 0) return
  await runAction(async signal => {
    await v3ExtensionsApi.pinArticle(aid, Number(pinForm.pinOrder) || 1, signal)
    pinForm.articleId = ''
    await loadAll()
  }, t('admin.v3.saved'))
}

async function unpin(articleId: number) {
  await runAction(async signal => {
    await v3ExtensionsApi.unpinArticle(articleId, signal)
    await loadAll()
  }, t('admin.v3.saved'))
}

async function runPrepublishCheck() {
  await runAction(async signal => {
    prepublishResult.value = await v3ExtensionsApi.prepublishCheck({
      title: checkForm.title,
      body: checkForm.body,
      summary: checkForm.summary,
    }, signal)
  })
}

async function runServerPreview() {
  await runAction(async signal => {
    previewResult.value = await v3ExtensionsApi.previewMarkdown(checkForm.body, signal)
  })
}

function triggerDownload(blob: Blob, filename: string) {
  const url = URL.createObjectURL(blob)
  const link = document.createElement('a')
  link.href = url
  link.download = filename
  link.click()
  setTimeout(() => URL.revokeObjectURL(url), 1000)
}

async function downloadAllZip() {
  await runAction(async signal => {
    const { blob, filename } = await v3ExtensionsApi.exportAllZip(signal)
    triggerDownload(blob, filename || 'fsusblog-export.zip')
  }, t('admin.v3.saved'))
}

async function downloadSingleMarkdown() {
  const aid = Number(exportArticleId.value)
  if (!Number.isInteger(aid) || aid <= 0) return
  await runAction(async signal => {
    const { blob } = await v3ExtensionsApi.exportArticleMarkdown(aid, signal)
    triggerDownload(blob, `article-${aid}.md`)
  }, t('admin.v3.saved'))
}

async function importMarkdown() {
  if (!importForm.markdown.trim() && !importForm.title.trim()) return
  await runAction(async signal => {
    const res = await v3ExtensionsApi.importArticleMarkdown({
      title: importForm.title.trim() || undefined,
      summary: importForm.summary.trim() || undefined,
      markdown: importForm.markdown,
      published: importForm.published,
    }, signal)
    notice.value = `Imported ${res.importedCount}: #${res.articleIds.join(', #')}`
    importForm.title = ''
    importForm.summary = ''
    importForm.markdown = ''
  })
}

async function importZipFile(event: Event) {
  const input = event.target as HTMLInputElement
  const file = input.files?.[0]
  if (!file) return
  await runAction(async signal => {
    const buf = new Uint8Array(await file.arrayBuffer())
    const res = await v3ExtensionsApi.importZipArchive(buf, signal)
    notice.value = `Imported ${res.importedCount} articles from ZIP`
    if (zipFileInput.value) zipFileInput.value.value = ''
  })
}

onMounted(() => { void loadAll() })
</script>

<template>
  <div class="v3-authoring-tools">
    <FsusAlert v-if="error" :title="t(error)" tone="danger" :closable="false" show-icon />
    <FsusAlert v-if="notice" :title="notice" tone="success" :closable="false" show-icon />
    <FsusSkeleton v-if="loading && !templates.length && !pins.length" :rows="2" animated />

    <FsusSettingsSection v-bind="({ 'data-fsus-density': 'compact', 'aria-labelledby': 'v3-tpl-h' }) as HTMLAttributes">
      <header class="v3-section-header">
        <h2 id="v3-tpl-h">{{ t('admin.v3.authoring.templatesTitle') }}</h2>
        <FsusButton native-type="button" variant="ghost" :loading="loading" @click="loadAll">{{ t('admin.v3.refresh') }}</FsusButton>
      </header>
      <form class="v3-form" @submit.prevent="saveTemplate">
        <div class="v3-field-grid">
          <div class="v3-field">
            <label for="v3-tpl-name">Template Name</label>
            <FsusInput id="v3-tpl-name" :model-value="tplForm.name" @update:model-value="v => tplForm.name = String(v)"  v-bind="{ required: true }" />
          </div>
          <div class="v3-field">
            <label for="v3-tpl-title">Title Template</label>
            <FsusInput id="v3-tpl-title" :model-value="tplForm.titleTemplate" @update:model-value="v => tplForm.titleTemplate = String(v)" placeholder="Release Notes: ..." />
          </div>
          <div class="v3-field">
            <label for="v3-tpl-tags">Tags (comma-separated)</label>
            <FsusInput id="v3-tpl-tags" :model-value="tplForm.tagsText" @update:model-value="v => tplForm.tagsText = String(v)" placeholder="release, engineering" />
          </div>
        </div>
        <div class="v3-field">
          <label for="v3-tpl-body">Markdown Body Template</label>
          <FsusInput id="v3-tpl-body" :model-value="tplForm.bodyTemplate" @update:model-value="v => tplForm.bodyTemplate = String(v)" type="textarea" v-bind="{ rows: 3 }" />
        </div>
        <FsusInlineActions v-bind="({ 'data-fsus-density': 'compact' }) as HTMLAttributes">
          <FsusButton native-type="submit" variant="primary" :loading="actionBusy">{{ t('admin.v3.authoring.saveTemplate') }}</FsusButton>
        </FsusInlineActions>
      </form>
      <FsusResourceList v-if="templates.length">
        <FsusResourceListItem v-for="tpl in templates" :key="tpl.id">
          <div class="v3-row">
            <div class="v3-row-main">
              <strong>{{ tpl.name }}</strong>
              <div class="v3-meta">
                <code>{{ tpl.id }}</code>
                <span v-if="tpl.titleTemplate">{{ tpl.titleTemplate }}</span>
                <FsusTag v-for="tag in tpl.tags" :key="tag" size="sm" tone="info">{{ tag }}</FsusTag>
              </div>
            </div>
            <FsusButton native-type="button" variant="ghost" @click="deleteTemplate(tpl.id)">{{ t('admin.v3.delete') }}</FsusButton>
          </div>
        </FsusResourceListItem>
      </FsusResourceList>
      <FsusEmptyState v-else :title="t('admin.v3.empty')" />
    </FsusSettingsSection>

    <FsusSettingsSection v-bind="({ 'data-fsus-density': 'compact', 'aria-labelledby': 'v3-pins-h' }) as HTMLAttributes">
      <h2 id="v3-pins-h" class="v3-subheading">{{ t('admin.v3.authoring.pinsTitle') }}</h2>
      <form class="v3-form" @submit.prevent="savePin">
        <div class="v3-field-grid">
          <div class="v3-field">
            <label for="v3-pin-aid">Article ID</label>
            <FsusInput id="v3-pin-aid" :model-value="pinForm.articleId" @update:model-value="v => pinForm.articleId = String(v)"  v-bind="{ inputmode: 'numeric', required: true }" />
          </div>
          <div class="v3-field">
            <label for="v3-pin-ord">Pin Order</label>
            <FsusInput id="v3-pin-ord" :model-value="pinForm.pinOrder" @update:model-value="v => pinForm.pinOrder = String(v)"  v-bind="{ inputmode: 'numeric' }" />
          </div>
        </div>
        <FsusInlineActions v-bind="({ 'data-fsus-density': 'compact' }) as HTMLAttributes">
          <FsusButton native-type="submit" variant="primary" :loading="actionBusy">{{ t('admin.v3.authoring.pinArticle') }}</FsusButton>
        </FsusInlineActions>
      </form>
      <FsusResourceList v-if="pins.length">
        <FsusResourceListItem v-for="pin in pins" :key="pin.articleId">
          <div class="v3-row">
            <span>Article <strong>#{{ pin.articleId }}</strong> · Order {{ pin.pinOrder }}</span>
            <FsusButton native-type="button" variant="ghost" @click="unpin(pin.articleId)">{{ t('admin.v3.authoring.unpin') }}</FsusButton>
          </div>
        </FsusResourceListItem>
      </FsusResourceList>
      <FsusEmptyState v-else :title="t('admin.v3.empty')" />
    </FsusSettingsSection>

    <FsusSettingsSection v-bind="({ 'data-fsus-density': 'compact', 'aria-labelledby': 'v3-check-h' }) as HTMLAttributes">
      <h2 id="v3-check-h" class="v3-subheading">{{ t('admin.v3.authoring.checkTitle') }}</h2>
      <div class="v3-form">
        <div class="v3-field-grid">
          <div class="v3-field">
            <label for="v3-chk-title">Title</label>
            <FsusInput id="v3-chk-title" :model-value="checkForm.title" @update:model-value="v => checkForm.title = String(v)" />
          </div>
          <div class="v3-field">
            <label for="v3-chk-summary">Summary</label>
            <FsusInput id="v3-chk-summary" :model-value="checkForm.summary" @update:model-value="v => checkForm.summary = String(v)" />
          </div>
        </div>
        <div class="v3-field">
          <label for="v3-chk-body">Markdown Body</label>
          <FsusInput id="v3-chk-body" :model-value="checkForm.body" @update:model-value="v => checkForm.body = String(v)" type="textarea" v-bind="{ rows: 4 }" />
        </div>
        <FsusInlineActions v-bind="({ 'data-fsus-density': 'compact' }) as HTMLAttributes">
          <FsusButton native-type="button" variant="primary" :loading="actionBusy" @click="runPrepublishCheck">{{ t('admin.v3.authoring.runCheck') }}</FsusButton>
          <FsusButton native-type="button" :loading="actionBusy" @click="runServerPreview">{{ t('admin.v3.authoring.runPreview') }}</FsusButton>
        </FsusInlineActions>

        <template v-if="prepublishResult">
          <FsusAlert
            :tone="prepublishResult.passed ? 'success' : 'warning'"
            :title="prepublishResult.passed ? 'Prepublish check passed' : prepublishResult.issues.join(' · ')"
            :closable="false"
            show-icon
          />
          <FsusKeyValueGrid v-bind="({ 'data-fsus-density': 'compact' }) as HTMLAttributes">
            <FsusKeyValueItem label="Headings" :value="String(prepublishResult.headingCount)" />
            <FsusKeyValueItem label="Math / Code" :value="`${prepublishResult.hasMath} / ${prepublishResult.hasCodeFence}`" />
            <FsusKeyValueItem label="Sensitive Matches" :value="String(prepublishResult.sensitiveMatches)" />
          </FsusKeyValueGrid>
        </template>

        <div v-if="previewResult" class="v3-preview-summary">
          <div class="v3-meta">
            <FsusTag size="sm" tone="info">ToC: {{ previewResult.toc.length }}</FsusTag>
            <FsusTag v-if="previewResult.hasMath" size="sm" tone="info">Math</FsusTag>
            <FsusTag v-if="previewResult.hasMermaid" size="sm" tone="info">Mermaid</FsusTag>
            <FsusTag v-if="previewResult.hasCodeFence" size="sm" tone="info">Code</FsusTag>
          </div>
          <ul v-if="previewResult.toc.length" class="v3-toc-list">
            <li v-for="h in previewResult.toc" :key="h.slug">H{{ h.level }} · {{ h.text }} (<code>#{{ h.slug }}</code>)</li>
          </ul>
        </div>
      </div>
    </FsusSettingsSection>

    <FsusSettingsSection v-bind="({ 'data-fsus-density': 'compact', 'aria-labelledby': 'v3-io-h' }) as HTMLAttributes">
      <h2 id="v3-io-h" class="v3-subheading">{{ t('admin.v3.authoring.ioTitle') }}</h2>
      <div class="v3-two-col">
        <div class="v3-form">
          <FsusInlineActions v-bind="({ 'data-fsus-density': 'compact' }) as HTMLAttributes">
            <FsusButton native-type="button" variant="primary" :loading="actionBusy" @click="downloadAllZip">{{ t('admin.v3.authoring.exportZip') }}</FsusButton>
          </FsusInlineActions>
          <div class="v3-field">
            <label for="v3-exp-aid">Article ID (Markdown export)</label>
            <FsusInput id="v3-exp-aid" :model-value="exportArticleId" @update:model-value="v => exportArticleId = String(v)"  v-bind="{ inputmode: 'numeric' }" />
          </div>
          <FsusInlineActions v-bind="({ 'data-fsus-density': 'compact' }) as HTMLAttributes">
            <FsusButton native-type="button" :disabled="!exportArticleId.trim() || actionBusy" @click="downloadSingleMarkdown">
              {{ t('admin.v3.authoring.exportOne') }}
            </FsusButton>
          </FsusInlineActions>
          <div class="v3-field">
            <label for="v3-zip-upload">{{ t('admin.v3.authoring.importZip') }}</label>
            <input id="v3-zip-upload" ref="zipFileInput" type="file" accept=".zip,application/zip" @change="importZipFile">
          </div>
        </div>

        <form class="v3-form" @submit.prevent="importMarkdown">
          <div class="v3-field">
            <label for="v3-imp-title">Title (optional if frontmatter present)</label>
            <FsusInput id="v3-imp-title" :model-value="importForm.title" @update:model-value="v => importForm.title = String(v)" />
          </div>
          <div class="v3-field">
            <label for="v3-imp-md">Markdown Content</label>
            <FsusInput id="v3-imp-md" :model-value="importForm.markdown" @update:model-value="v => importForm.markdown = String(v)" type="textarea" v-bind="{ rows: 4, required: true }" />
          </div>
          <label class="v3-switch-row">
            <span>Publish immediately</span>
            <FsusSwitch v-model="importForm.published" />
          </label>
          <FsusInlineActions v-bind="({ 'data-fsus-density': 'compact' }) as HTMLAttributes">
            <FsusButton native-type="submit" variant="primary" :loading="actionBusy">{{ t('admin.v3.authoring.importMd') }}</FsusButton>
          </FsusInlineActions>
        </form>
      </div>
    </FsusSettingsSection>
  </div>
</template>

<style scoped>
.v3-authoring-tools, .v3-form { display: grid; gap: var(--fsus-space-4); min-width: 0; }
.v3-section-header { display: flex; flex-wrap: wrap; align-items: center; justify-content: space-between; gap: var(--fsus-space-3); }
.v3-section-header h2, .v3-subheading { margin: 0; font-size: var(--fsus-typography-heading-sm-size); }
.v3-field-grid { display: grid; gap: var(--fsus-space-3); grid-template-columns: repeat(auto-fit, minmax(min(100%, 13rem), 1fr)); }
.v3-two-col { display: grid; gap: var(--fsus-space-4); grid-template-columns: repeat(auto-fit, minmax(min(100%, 18rem), 1fr)); }
.v3-field { display: grid; gap: var(--fsus-space-1); min-width: 0; }
.v3-field label { font-size: var(--fsus-typography-caption-md-size); font-weight: 500; color: var(--fsus-color-text-primary); }
.v3-switch-row { display: flex; align-items: center; justify-content: space-between; gap: var(--fsus-space-2); font-size: var(--fsus-typography-body-md-size); }
.v3-row { display: flex; flex-wrap: wrap; align-items: center; justify-content: space-between; gap: var(--fsus-space-2); width: 100%; }
.v3-row-main { display: grid; gap: var(--fsus-space-1); min-width: 0; }
.v3-meta { display: flex; flex-wrap: wrap; align-items: center; gap: var(--fsus-space-2); color: var(--fsus-color-text-quiet); font-size: var(--fsus-typography-caption-md-size); }
.v3-preview-summary { display: grid; gap: var(--fsus-space-2); padding-block-start: var(--fsus-space-3); border-block-start: 1px solid var(--fsus-border); }
.v3-toc-list { margin: 0; padding-inline-start: 1.25rem; font-size: var(--fsus-typography-caption-md-size); color: var(--fsus-color-text-quiet); }
</style>
