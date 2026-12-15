<script setup lang="ts">
import { t } from '../siteLocale'
import { computed, nextTick, onScopeDispose, ref, shallowRef, useId, watch } from 'vue'
import { FsusAlert, FsusButton, FsusCheckbox, FsusDialog, FsusFormItem, FsusInput } from '@ozwasyd/fsusui'
import { ApiError } from '../../contracts/aeds'
import {
  compareDraftRevision, compareRevisionMetadata, draftRevisionHistory, validRollbackReason, type RevisionHistoryItem,
} from '../../contracts/revision-history'
import { draftSummary, type DraftSummaryEdit } from '../../contracts/article-summary-client'
import type { ArticleTaxonomy } from '../../contracts/author-articles'
import type { Draft, RevisionComparison } from '../../contracts/wire-records-authoring.generated'
import MarkdownExportControl from './MarkdownExportControl.vue'
import DocumentExportTasks from './DocumentExportTasks.vue'
import RevisionPropertyPage from './RevisionPropertyPage.vue'
import { credentialEpoch, currentAuthorSession as currentSession, identityEpoch } from '../session'
import type { HistoricalSearchSeek } from './canvasEditorHandoff'
import { focusInspectorOpener } from './inspectorFocus'
import { textareaSourceRange, verifySourceMatch } from './sourceCoordinates'

const props = defineProps<{
  articleId: number
  revision: bigint
  canRollback: boolean
  historicalSeek?: HistoricalSearchSeek
  inspectorReady: boolean
  editorDraft?: Draft
  editorSummary?: DraftSummaryEdit
  editorTaxonomy?: { articleId: number; revision: bigint; identity: number; category: ArticleTaxonomy | null; tags: ArticleTaxonomy[] }
}>()
const emit = defineEmits<{
  restore: [selection: { sourceRevision: bigint; reason: string }]
  'comparison-modal': [active: boolean]
  'historical-revealed': [seek: HistoricalSearchSeek, success: boolean]
  'historical-closed': [seek: HistoricalSearchSeek]
}>()
const open = ref(false)
const items = shallowRef<readonly RevisionHistoryItem[]>([])
const cursor = ref<string | null>(null)
const published = ref<bigint | null>(null)
const pair = shallowRef<RevisionComparison>()
const pairCredential = ref<string>()
const compareEditor = ref(false)
const historical = shallowRef<{ seek: HistoricalSearchSeek; source: string }>()
const historicalControl = ref<HTMLTextAreaElement>()
const exportFormats = [undefined, 'docx', 'html', 'epub', 'pdf'] as const
const historicalLabel = {
  get title() { return t('author.revisionHistory.earlier.revision.title') },
  get body() { return t('author.revisionHistory.earlier.revision.markdown') },
  get summary() { return t('author.revisionHistory.earlier.revision.summary') },
  get heading() { return t('author.revisionHistory.earlier.revision.markdown') },
} as const
const comparisonOpen = ref(false)
const propertiesOpen = ref(false)
const metadataOpen = ref(false)
const metadata = shallowRef<Awaited<ReturnType<typeof compareRevisionMetadata>>>()
const metadataFailure = ref('')
let ownsModal = false
const comparisonError = ref('')
const reason = ref('')
const error = ref('')
const loading = ref(false)
const comparing = ref(false)
const date = new Intl.DateTimeFormat(undefined, { dateStyle: 'medium', timeStyle: 'short' })
const allowed = computed(() => !!pair.value && props.canRollback && validRollbackReason(reason.value.trim()))
const compareId = useId()
const editor = computed(() => {
  const live = props.editorDraft
  return pair.value && live?.id === pair.value.id && live.revision === pair.value.revision &&
    pairCredential.value && currentSession.value?.siteSessionId === pairCredential.value ? live : undefined
})
const usingEditor = computed(() => compareEditor.value && !!editor.value)
const sources = computed(() => {
  const saved = pair.value
  if (!saved) return []
  const current = usingEditor.value && editor.value ? editor.value : saved
  return [
    { key: 'earlier', label: t('author.revisionHistory.earlier.revision'), coordinate: String(saved.sourceRevision), title: saved.sourceTitle, body: saved.sourceBody },
    { key: 'current', label: usingEditor.value ? t('author.revisionHistory.current.editor') : t('author.revisionHistory.current.saved.revision'),
      coordinate: usingEditor.value ? `Based on saved revision ${saved.revision}` : String(saved.revision), title: current.title, body: current.body },
  ]
})
const changed = computed(() => {
  const [earlier, current] = sources.value
  if (earlier && current) return {
    title: earlier.title !== current.title, body: earlier.body !== current.body,
    markdownDelta: earlier.body.length - current.body.length,
  }
})
const comparisonMetadata = computed(() => {
  const saved = metadata.value
  const live = editor.value
  if (!saved || !usingEditor.value || !live) return saved
  const summary = props.editorSummary
  const taxonomy = props.editorTaxonomy
  const current = { ...saved.current }
  if (summary?.articleId === live.id && summary.revision === live.revision && summary.credential === pairCredential.value)
    current.summary = summary.text
  if (taxonomy?.articleId === live.id && taxonomy.revision === live.revision && taxonomy.identity === identityEpoch.value) {
    current.category = taxonomy.category
    current.tags = taxonomy.tags
  }
  return { source: saved.source, current }
})
const metadataChanges = computed(() => {
  if (!comparisonMetadata.value) return ''
  const { source, current } = comparisonMetadata.value
  const tags = (item: typeof source) => item.tags.map(tag => tag.id).join(',')
  return [source.summary !== current.summary ? t('author.revisionHistory.summary.changed') : t('author.revisionHistory.summary.unchanged'),
    source.category?.id !== current.category?.id ? t('author.revisionHistory.category.changed') : t('author.revisionHistory.category.unchanged'),
    tags(source) !== tags(current) ? t('author.revisionHistory.tags.changed') : t('author.revisionHistory.tags.unchanged'),
    !source.cover && !current.cover ? '' : source.cover === current.cover ? t('author.revisionHistory.cover.unchanged') : t('author.revisionHistory.cover.changed')].filter(Boolean).join(' ')
})
let historyRequest: AbortController | undefined
let compareRequest: AbortController | undefined
let comparisonOpener: HTMLButtonElement | undefined

function clearHistoryList() {
  items.value = []
  cursor.value = null
  published.value = null
  loading.value = false
}

function reset() {
  historyRequest?.abort()
  closeComparison()
  clearHistoryList()
  error.value = ''
}

function closeComparison() {
  const source = historical.value
  comparisonOpen.value = false
  propertiesOpen.value = false
  metadataOpen.value = false
  compareRequest?.abort()
  pair.value = undefined
  pairCredential.value = undefined
  compareEditor.value = false
  historical.value = undefined
  reason.value = ''
  comparisonError.value = ''
  comparing.value = false
  if (source) emit('historical-closed', source.seek)
}

function releaseComparisonModal() {
  if (!ownsModal) return
  ownsModal = false
  emit('comparison-modal', false)
}

function openComparisonModal() {
  if (!ownsModal) {
    ownsModal = true
    emit('comparison-modal', true)
  }
  comparisonOpen.value = true
}

watch(comparisonOpen, (shown, _, cleanup) => {
  let current = true
  cleanup(() => { current = false })
  void nextTick(() => {
    if (!current || comparisonOpen.value !== shown) return
    if (shown) {
      revealHistorical()
      return
    }
    releaseComparisonModal()
    const opener = comparisonOpener
    comparisonOpener = undefined
    if (opener) void nextTick(() => {
      if (current && !comparisonOpen.value) focusInspectorOpener(opener, null)
    })
  })
}, { flush: 'post' })

async function load(more = false) {
  if (loading.value || (more && !cursor.value)) return
  const controller = historyRequest = new AbortController()
  loading.value = true
  error.value = ''
  try {
    const result = await draftRevisionHistory(props.articleId, props.revision, controller.signal, more ? cursor.value! : undefined)
    if (controller.signal.aborted) return
    items.value = more ? [...items.value, ...result.items] : result.items
    published.value = result.publishedRevision
    cursor.value = result.nextCursor
  } catch (cause) {
    if (!controller.signal.aborted) {
      if (more && cause instanceof ApiError && cause.status === 400) {
        reset()
        error.value = t('author.revisionHistory.the.revision.page.expired.reload.revisions')
      } else {
        requestError(cause)
      }
    }
  } finally {
    if (!controller.signal.aborted) loading.value = false
  }
}

async function compare(source: bigint, event: MouseEvent) {
  comparisonOpener = event.currentTarget instanceof HTMLButtonElement ? event.currentTarget : undefined
  compareRequest?.abort()
  propertiesOpen.value = false
  metadataOpen.value = false
  const controller = compareRequest = new AbortController()
  openComparisonModal()
  comparing.value = true
  comparisonError.value = ''
  reason.value = ''
  pair.value = undefined
  pairCredential.value = undefined
  compareEditor.value = false
  const session = currentSession.value?.siteSessionId
  try {
    const result = await compareDraftRevision(props.articleId, props.revision, source, controller.signal, session)
    if (!controller.signal.aborted) {
      pairCredential.value = session
      pair.value = result
    }
  } catch (cause) {
    if (controller.signal.aborted) return
    if (cause instanceof ApiError && [401, 403, 409].includes(cause.status)) {
      historyRequest?.abort()
      clearHistoryList()
      error.value = cause.status === 409 ? t('author.revisionHistory.load.the.current.draft.to.view.revision.history') : t('author.revisionHistory.revision.history.is.unavailable')
      comparisonError.value = cause.status === 409 ? t('author.revisionHistory.the.saved.draft.changed.load.its.current.revision.and') : t('author.revisionHistory.this.comparison.is.unavailable')
    } else {
      comparisonError.value = cause instanceof ApiError && cause.status === 404
        ? t('author.revisionHistory.the.selected.revision.is.unavailable')
        : t('author.revisionHistory.could.not.load.both.revisions.close.the.comparison.and')
    }
  } finally {
    if (!controller.signal.aborted) comparing.value = false
  }
}

watch([metadataOpen, pair, credentialEpoch], async ([show, selected], _, cleanup) => {
  metadata.value = undefined
  metadataFailure.value = ''
  if (!show || !selected) return
  const session = currentSession.value?.siteSessionId
  if (!session) {
    metadataFailure.value = t('author.revisionHistory.a_current_author_session_is_required_for_saved_metadata')
    return
  }
  const controller = new AbortController()
  cleanup(() => controller.abort())
  try {
    const fields = await compareRevisionMetadata(selected.id, selected.revision, selected.sourceRevision, session, controller.signal)
    if (!controller.signal.aborted) metadata.value = fields
  } catch (cause) {
    if (!controller.signal.aborted) metadataFailure.value = cause instanceof ApiError && cause.status === 409
      ? t('author.revisionHistory.the.saved.draft.or.session.changed.reopen.the.comparison') : t('author.revisionHistory.saved.metadata.is.unavailable')
  }
}, { flush: 'sync' })

async function readHistoricalSource(seek: HistoricalSearchSeek, signal: AbortSignal) {
  const { target, currentRevision, credential } = seek
  if (target.field === 'summary') {
    const summary = await draftSummary(target.articleId, currentRevision, credential, signal, target.revision)
    return summary.text
  }
  const pair = await compareDraftRevision(target.articleId, currentRevision, target.revision, signal, credential)
  return target.field === 'title' ? pair.sourceTitle : pair.sourceBody
}

function revealHistorical() {
  const view = historical.value
  if (!view) return
  const { seek, source } = view
  const input = historicalControl.value
  const { sourceStart: start, sourceEnd: end } = seek.target
  const range = input && seek.current() && textareaSourceRange(source, input.value, { start, end }, 'native')
  let success = false
  if (input && range && input.isConnected && input.readOnly && !input.closest('[inert]') && input.getClientRects().length) {
    input.focus()
    if (document.activeElement === input && seek.current()) {
      input.setSelectionRange(range.start, range.end)
      success = input.selectionStart === range.start && input.selectionEnd === range.end
    }
  }
  emit('historical-revealed', seek, success)
}

watch([() => props.historicalSeek, () => props.inspectorReady], async ([seek, inspectorReady], _, cleanup) => {
  if (!seek || !inspectorReady) return
  const request = new AbortController()
  cleanup(() => {
    request.abort()
    if (historical.value?.seek === seek) closeComparison()
  })
  const current = () => !request.signal.aborted && props.historicalSeek === seek && seek.current() && props.inspectorReady &&
    props.articleId === seek.target.articleId && props.revision === seek.currentRevision && !ownsModal
  try {
    if (current()) {
      const signal = AbortSignal.any([request.signal, AbortSignal.timeout(10_000)])
      const source = await readHistoricalSource(seek, signal)
      if (current() && await verifySourceMatch(source, seek.target) && current() && !signal.aborted) {
        historical.value = { seek, source }
        openComparisonModal()
        return
      }
    }
  } catch {
    // An inaccessible or changed source is never mounted in the dialog.
  }
  if (!request.signal.aborted && props.historicalSeek === seek) emit('historical-revealed', seek, false)
}, { immediate: true, flush: 'post' })

function requestError(cause: unknown) {
  if (cause instanceof ApiError && [401, 403, 404, 409].includes(cause.status)) {
    reset()
    error.value = cause.status === 409 ? t('author.revisionHistory.load.the.current.draft.to.view.revision.history') : t('author.revisionHistory.revision.history.is.unavailable')
  } else {
    error.value = t('author.revisionHistory.could.not.load.the.revision.try.again')
  }
}

function toggle(event: Event) {
  open.value = (event.currentTarget as HTMLDetailsElement).open
}

function restore() {
  if (!allowed.value || !pair.value) return
  const selection = { sourceRevision: pair.value.sourceRevision, reason: reason.value.trim() }
  closeComparison()
  emit('restore', selection)
}

watch(() => [open.value, props.articleId, props.revision], () => {
  reset()
  if (open.value && props.articleId > 0) void load()
}, { flush: 'sync' })
watch(credentialEpoch, () => {
  historyRequest?.abort()
  compareRequest?.abort()
  compareEditor.value = false
  pairCredential.value = undefined
  if (historical.value) closeComparison()
  if (comparisonOpen.value && comparing.value) {
    comparing.value = false
    comparisonError.value = t('author.revisionHistory.the.session.renewed.while.loading.close.the.comparison.and')
  }
  clearHistoryList()
  if (open.value && props.articleId > 0) void load()
}, { flush: 'sync' })
onScopeDispose(() => {
  historyRequest?.abort()
  compareRequest?.abort()
  releaseComparisonModal()
})
</script>

<template>
  <details class="revision-history" @toggle="toggle">
    <summary>{{ t('author.revisionHistory.revision.history') }}</summary>
    <p v-if="loading" class="revision-status" role="status">{{ t('author.revisionHistory.loading.revisions') }}</p>
    <FsusAlert v-if="error" :title="error" tone="danger" :closable="false" :show-icon="false" />
    <div v-if="error && !items.length" class="revision-actions">
      <FsusButton variant="ghost" size="sm" @click="load()">{{ t('author.revisionHistory.reload.revisions') }}</FsusButton>
    </div>
    <ul v-if="items.length" class="revision-items">
      <li v-for="item in items" :key="item.revision.toString()" class="revision-item">
        <div class="revision-item__title">{{ t('author.revisionHistory.revision', { p0: String(item.title), p1: String(item.revision) }) }}</div>
        <div class="revision-item__meta">
          <small>{{ date.format(item.savedAt) }}</small>
          <span v-if="item.revision === props.revision" class="revision-item__badge">{{ t('author.revisionHistory.current.draft') }}</span>
          <span v-if="item.revision === published" class="revision-item__badge revision-item__badge--published">{{ t('author.revisionHistory.published') }}</span>
        </div>
        <p v-if="item.sourceRevision" class="revision-item__note">{{ t('author.revisionHistory.restored.from.revision', { p0: String(item.sourceRevision), p1: String(item.reason) }) }}</p>
        <div v-if="item.revision < props.revision" class="revision-actions">
          <FsusButton variant="ghost" size="sm" v-bind="{ 'aria-haspopup': 'dialog' }" @click="compare(item.revision, $event)">
            {{ t('author.revisionHistory.compare.revision', { p0: String(item.revision) }) }}
          </FsusButton>
        </div>
      </li>
    </ul>
    <div v-if="cursor" class="revision-actions">
      <FsusButton :disabled="loading" variant="ghost" size="sm" @click="load(true)">{{ t('admin.moderation.m43') }}</FsusButton>
    </div>
    <FsusDialog
      :open="comparisonOpen" :title="historical ? t('author.revisionHistory.historical.search.position') : t('author.revisionHistory.revision.comparison')" destroy-on-close
      width="min(72rem, calc(100vw - 2rem))"
      @update:open="value => { if (!value) closeComparison() }"
    >
      <section v-if="historical" class="revision-comparison">
        <p>{{ t('author.revisionHistory.earlier.saved.revision', { p0: String(historical.seek.target.revision) }) }}</p>
        <textarea ref="historicalControl" class="historical-source" :value="historical.source"
          :aria-label="historicalLabel[historical.seek.target.field]" readonly rows="8" />
      </section>
      <p v-if="comparing" role="status">{{ t('author.revisionHistory.loading.both.saved.revisions') }}</p>
      <FsusAlert v-if="comparisonError" :title="comparisonError" tone="danger" :closable="false" :show-icon="false" />
      <div v-if="pair && changed" class="revision-comparison">
        <FsusCheckbox v-if="editor" :model-value="compareEditor" @update:model-value="compareEditor = $event === true">{{ t('author.revisionHistory.compare.with.current.editor') }}</FsusCheckbox>
        <p>{{ changed.title ? t('author.revisionHistory.title_changed') : t('author.revisionHistory.title_unchanged') }} {{ changed.body ? t('author.revisionHistory.markdown_changed') : t('author.revisionHistory.markdown_unchanged') }}</p>
        <p v-if="changed.body">{{ t('author.revisionHistory.earlier.markdown.length.difference.utf.16', { p0: String(changed.markdownDelta > 0 ? '+' : ''), p1: String(changed.markdownDelta) }) }}</p>
        <div class="revision-sources">
          <section v-for="source in sources" :key="source.key" class="revision-source" :aria-labelledby="`${compareId}-${source.key}`">
            <h3 :id="`${compareId}-${source.key}`">{{ source.label }} · {{ source.coordinate }}</h3>
            <p>{{ source.title }}</p>
            <pre tabindex="0" :aria-label="`${source.label} Markdown`">{{ source.body }}</pre>
          </section>
        </div>
        <details @toggle="metadataOpen = ($event.currentTarget as HTMLDetailsElement).open">
          <summary>{{ usingEditor ? t('author.revisionHistory.summary.and.classification') : t('author.revisionHistory.saved.summary.and.classification') }}</summary>
          <p v-if="metadataOpen && !metadata && !metadataFailure" role="status">{{ t('author.revisionHistory.loading.saved.metadata') }}</p>
          <p v-if="metadataFailure" role="alert">{{ metadataFailure }}</p>
          <template v-if="comparisonMetadata">
            <p>{{ metadataChanges }}</p>
            <div class="revision-sources">
              <section v-for="(fields, index) in [comparisonMetadata.source, comparisonMetadata.current]" :key="index" class="revision-source">
                <h4>{{ sources[index].label }}</h4>
                <dl class="revision-metadata">
                  <dt>{{ t('author.revisionHistory.summary') }}</dt><dd>{{ fields.summary || t('author.revisionHistory.no.saved.summary') }}</dd>
                  <dt>{{ t('page.category') }}</dt><dd>{{ fields.category?.name ?? t('author.taxonomy.noCategory') }}</dd>
                  <dt>{{ t('admin.taxonomy.m6') }}</dt><dd>{{ fields.tags.map(tag => tag.name).join(', ') || t('author.revisionHistory.no.tags') }}</dd>
                  <template v-if="comparisonMetadata.source.cover || comparisonMetadata.current.cover">
                    <dt>{{ t('author.revisionHistory.cover') }}</dt><dd>{{ fields.cover ? t('author.revisionHistory.private.image', { id: fields.cover }) : t('author.revisionHistory.no.draft.cover') }}</dd>
                  </template>
                </dl>
              </section>
            </div>
          </template>
        </details>
        <details @toggle="propertiesOpen = ($event.currentTarget as HTMLDetailsElement).open">
          <summary>{{ t('author.revisionHistory.saved.properties') }}</summary>
          <div v-if="propertiesOpen" class="revision-sources">
            <RevisionPropertyPage :article-id="pair.id" :revision="pair.revision" :source-revision="pair.sourceRevision"
              :label="t('author.revisionHistory.earlier.saved.properties')" />
            <RevisionPropertyPage :article-id="pair.id" :revision="pair.revision" :source-revision="pair.revision"
              :label="t('author.revisionHistory.current.saved.properties')" />
          </div>
        </details>
        <div class="revision-export-row">
          <MarkdownExportControl v-for="format in exportFormats" :key="format ?? 'md'" size="sm"
            :article="props.articleId" :revision="props.revision" :selected="pair.sourceRevision" v-bind="format ? { format } : {}" />
        </div>
        <DocumentExportTasks :article="props.articleId" :revision="props.revision" :selected="pair.sourceRevision"
          :active="comparisonOpen" />
        <FsusFormItem :label="t('author.revisionHistory.reason.for.restoring.this.draft')">
          <FsusInput :model-value="reason" @update:model-value="reason = String($event)" />
        </FsusFormItem>
        <p class="revision-item__note">{{ t('author.revisionHistory.use.8.to.500.characters.restoring.copies.the') }}</p>
        <p v-if="!props.canRollback" class="revision-item__note">{{ t('author.revisionHistory.save.pending.changes.before.restoring.a.revision') }}</p>
        <div class="revision-actions">
          <FsusButton size="sm" variant="primary" :disabled="!allowed" @click="restore">{{ t('author.revisionHistory.restore.as.new.draft') }}</FsusButton>
        </div>
      </div>
    </FsusDialog>
  </details>
</template>

<style scoped>
.revision-history summary { cursor: pointer; }
.revision-status, .revision-item__note { margin: 0; font-size: var(--fsus-typography-caption-md-size); line-height: 1.5; color: var(--fsus-color-text-muted); }
.revision-status { padding-block-start: var(--fsus-space-2); }
.revision-items { display: grid; list-style: none; margin: var(--fsus-space-2) 0 0; padding: 0; }
.revision-item { display: grid; gap: var(--fsus-space-1); padding: var(--fsus-space-2) 0; border-block-start: 1px solid var(--fsus-color-border-lighter); overflow-wrap: anywhere; }
.revision-item:first-child { border-block-start: 0; padding-block-start: 0; }
.revision-item__title { font-size: var(--fsus-typography-body-md-size); font-weight: 500; line-height: 1.4; color: var(--fsus-color-text-primary); }
.revision-item__meta { display: flex; flex-wrap: wrap; align-items: center; gap: var(--fsus-space-1); color: var(--fsus-color-text-muted); font-size: var(--fsus-typography-caption-sm-size); font-variant-numeric: tabular-nums; }
.revision-item__badge { color: var(--fsus-color-text-muted); font-size: var(--fsus-typography-caption-sm-size); line-height: 1.3; }
.revision-item__badge--published { color: var(--fsus-color-action-primary); font-weight: 500; }
.revision-actions, .revision-export-row { display: flex; flex-wrap: wrap; align-items: center; gap: var(--fsus-space-2); padding-block-start: var(--fsus-space-1); }
.revision-comparison { display: grid; gap: var(--fsus-space-3); }
.historical-source { box-sizing: border-box; inline-size: 100%; max-block-size: min(55dvh, 24rem); padding: .65rem; color: var(--fsus-color-text-primary); background: var(--fsus-color-surface-base); border: 1px solid var(--fsus-color-border-subtle); border-radius: var(--fsus-radius-control); font: inherit; }
.revision-comparison p, .revision-source h3 { margin: 0; }
.revision-sources { display: grid; grid-template-columns: repeat(2, minmax(0, 1fr)); gap: var(--fsus-space-4); }
.revision-source { min-inline-size: 0; padding: var(--fsus-space-3); border: 1px solid var(--fsus-color-border-subtle); border-radius: var(--fsus-radius-control); background: var(--fsus-page); overflow-wrap: anywhere; }
.revision-source h3 { font-size: var(--fsus-typography-body-md-size); font-weight: 600; }
.revision-metadata dd { margin-inline-start: 0; white-space: pre-wrap; overflow-wrap: anywhere; }
.revision-source pre { font-family: ui-monospace, SFMono-Regular, Menlo, Monaco, Consolas, monospace; font-size: .8125rem; line-height: 1.6; white-space: pre-wrap; overflow-wrap: anywhere; max-block-size: min(40dvh, 24rem); overflow: auto; overscroll-behavior: contain; margin-block: var(--fsus-space-2) 0; padding: var(--fsus-space-2); border: 1px solid var(--fsus-color-border-lighter); border-radius: var(--fsus-radius-control-small); background: var(--fsus-paper); }
@media (max-width: 740px) { .revision-sources { grid-template-columns: minmax(0, 1fr); } }
</style>
