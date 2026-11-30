<script setup lang="ts">
import { t, type MessageKey } from '../siteLocale'
import { computed, onScopeDispose, ref, shallowRef, watch } from 'vue'
import { FsusAlert, FsusButton, FsusSelect } from '@ozwasyd/fsusui'
import { ApiError, ProtocolError } from '../../../Contracts/aeds'
import {
  cancelDocumentExportTask, createDocumentExportTask, downloadDocumentExportTask, listDocumentExportTasks,
  readExportFormattingReceipt, hasExportWarnings, documentWarningLabels, type DocumentExportWarning,
  type DocumentExportFailure, type DocumentExportFormat, type DocumentExportStatus, type DocumentExportTask,
} from '../../../Contracts/document-export-tasks'
import { credentialEpoch, currentAuthorSession as currentSession, identityEpoch, recheckCredential } from '../session'
import { downloadExport, exportFormatLabels } from './articleExport'

const props = defineProps<{ article: number; revision: bigint; selected: bigint; active: boolean; disabled?: boolean }>()
const enabled = document.head.querySelector<HTMLMetaElement>('meta[name="fsus-document-export-tasks"]')?.content === '1'
const pdfAvailable = document.head.querySelector<HTMLMetaElement>('meta[name="fsus-pdf-export"]')?.content === '1'
const formats: readonly DocumentExportFormat[] = pdfAvailable ? ['html', 'pdf', 'docx', 'epub'] : ['html', 'docx', 'epub']
const states: Record<DocumentExportStatus, MessageKey> = {
  queued: 'author.documentExportTasks.queued', running: 'author.documentExportTasks.running', succeeded: 'author.documentExportTasks.ready', failed: 'author.documentExportTasks.failed', cancelled: 'author.documentExportTasks.cancelled',
  blocked: 'author.documentExportTasks.blocked', cancelling: 'author.documentExportTasks.cancelling',
}
const failures: Record<Exclude<DocumentExportFailure, 'none'>, MessageKey> = {
  'unsupported-input': 'author.documentExportTasks.this.revision.exceeds.the.format.limits.or.contains.unsupported',
  'provider-unavailable': 'author.documentExportTasks.this.format.is.currently.unavailable', permission: 'author.documentExportTasks.the.saved.revision.is.no.longer.available',
  interruption: 'author.documentExportTasks.the.export.was.interrupted',
}
const open = ref(false)
const loading = ref(false)
const busy = ref(false)
const loaded = ref(false)
const now = ref(Date.now())
const listError = ref('')
const actionError = ref('')
const format = ref<DocumentExportFormat>('html')
const tasks = shallowRef<readonly DocumentExportTask[]>([])
const formattingWarnings = shallowRef<{ id: string; items: DocumentExportWarning[] }>()
const eligible = computed(() => enabled && !!currentSession.value?.canAuthor && !!currentSession.value?.siteSessionId)
const visible = computed(() => eligible.value && props.active && open.value)
const createKeys = new Map<DocumentExportFormat, string>()
let request: { kind: 'list' | 'action'; controller: AbortController } | undefined
let timer: ReturnType<typeof setTimeout> | undefined

function cancelable(task: DocumentExportTask) {
  return task.status === 'queued' || task.status === 'running'
}

function downloadable(task: DocumentExportTask, time = now.value) {
  return task.status === 'succeeded' && task.expiresUnixMs > BigInt(time)
}

function stop() {
  clearTimeout(timer)
  request?.controller.abort()
  request = undefined
  loading.value = busy.value = loaded.value = false
  tasks.value = []
  formattingWarnings.value = undefined
  listError.value = actionError.value = ''
}

function refreshWhenNeeded() {
  clearTimeout(timer)
  if (!visible.value || request) return
  if (!listError.value && tasks.value.some(task => cancelable(task) || task.status === 'cancelling')) {
    timer = setTimeout(() => { void load() }, 2000)
    return
  }
  const remaining = tasks.value
    .filter(task => downloadable(task))
    .map(task => Number(task.expiresUnixMs) - now.value)
  if (remaining.length) {
    timer = setTimeout(() => { now.value = Date.now(); refreshWhenNeeded() },
      Math.min(2_147_483_647, ...remaining))
  }
}

async function run(kind: 'list' | 'action', work: (handle: string, signal: AbortSignal, current: () => boolean) => Promise<void>) {
  const session = currentSession.value
  const handle = session?.siteSessionId
  if (!visible.value || !session || !handle || session.expiresAt <= Date.now() ||
      (request && (kind === 'list' || request.kind === 'action'))) return
  request?.controller.abort()
  clearTimeout(timer)
  const controller = new AbortController()
  const operation = request = { kind, controller }
  const { article, revision, selected } = props
  const identity = identityEpoch.value
  const credential = credentialEpoch.value
  const current = () => !controller.signal.aborted && request === operation && visible.value &&
    identity === identityEpoch.value && credential === credentialEpoch.value &&
    article === props.article && revision === props.revision && selected === props.selected &&
    currentSession.value?.siteSessionId === handle && currentSession.value.expiresAt > Date.now()
  loading.value = kind === 'list'
  busy.value = kind === 'action'
  const error = kind === 'list' ? listError : actionError
  error.value = ''
  try {
    await work(handle, controller.signal, current)
  } catch (cause) {
    if (!current()) return
    if (cause instanceof ApiError && cause.status === 401) await recheckCredential(handle, controller.signal)
    if (!current()) return
    error.value = cause instanceof ApiError && cause.status === 409
      ? t('author.documentExportTasks.the.draft.or.export.task.changed.refresh.tasks.or')
      : cause instanceof ApiError && [401, 403, 404, 410].includes(cause.status)
        ? t('author.documentExportTasks.this.export.is.no.longer.available')
        : kind === 'list' ? t('author.documentExportTasks.could.not.load.export.tasks.try.refreshing') : t('author.documentExportTasks.could.not.complete.the.export.request.try.again')
  } finally {
    if (request === operation) {
      request = undefined
      loading.value = busy.value = false
      now.value = Date.now()
      refreshWhenNeeded()
    }
  }
}

async function load() {
  await run('list', async (handle, signal, current) => {
    const result = await listDocumentExportTasks(props.article, handle, signal)
    if (!current()) return
    tasks.value = result
    for (const [format, id] of createKeys) {
      if (result.some(task => task.id === id)) createKeys.delete(format)
    }
    loaded.value = true
  })
}

function record(task: DocumentExportTask) {
  const present = tasks.value.findIndex(item => item.id === task.id)
  tasks.value = present === -1 ? [task, ...tasks.value].slice(0, 4) :
    tasks.value.map(item => item.id === task.id ? task : item)
  listError.value = ''
  loaded.value = true
}

async function create() {
  if (!visible.value || busy.value || props.disabled || !formats.includes(format.value)) return
  const selectedFormat = format.value
  const id = createKeys.get(selectedFormat) ?? crypto.randomUUID()
  createKeys.set(selectedFormat, id)
  await run('action', async (handle, signal, current) => {
    const task = await createDocumentExportTask({
      id, article: props.article, revision: props.revision, sourceRevision: props.selected, format: selectedFormat,
    }, handle, signal)
    if (!current()) return
    createKeys.delete(selectedFormat)
    record(task)
  })
}

async function cancel(task: DocumentExportTask) {
  if (!cancelable(task)) return
  await run('action', async (handle, signal, current) => {
    const result = await cancelDocumentExportTask(task.id, handle, signal)
    if (!current()) return
    if (result.article !== task.article || result.revision !== task.revision ||
        result.sourceRevision !== task.sourceRevision || result.format !== task.format)
      throw new ProtocolError('Unexpected document export coordinates')
    record(result)
  })
}

async function download(task: DocumentExportTask, action: 'export' | 'receipt' | 'review' = 'export') {
  if (!downloadable(task, Date.now())) return
  await run('action', async (handle, signal, current) => {
    const details = hasExportWarnings(task.format) && action !== 'export' ? await readExportFormattingReceipt(task, handle, signal) : undefined
    const blob = details?.file ?? await downloadDocumentExportTask(task, handle, signal, action === 'receipt')
    if (!current() || !downloadable(task, Date.now())) return
    if (details) formattingWarnings.value = { id: task.id, items: details.warnings }
    if (action === 'review') return
    downloadExport(blob, action === 'receipt' ? 'article.export-receipt.json' : `article.${task.format}`)
  })
}

function toggle(event: Event) {
  if (event.currentTarget instanceof HTMLDetailsElement) open.value = event.currentTarget.open
}

watch(eligible, allowed => { if (!allowed) open.value = false }, { flush: 'sync' })
watch([() => props.article, () => props.revision, () => props.selected, identityEpoch], () => createKeys.clear(), { flush: 'sync' })
watch([() => props.article, () => props.revision, () => props.selected, credentialEpoch, visible], () => {
  stop()
  if (visible.value) void load()
}, { flush: 'sync' })
onScopeDispose(stop)
</script>

<template>
  <details v-if="eligible" class="document-export-tasks" @toggle="toggle">
    <summary>{{ t('author.documentExportTasks.document.export.tasks') }}</summary>
    <div class="document-export-content" role="region" :aria-label="t('author.documentExportTasks.document.export.tasks')">
      <p class="document-export-note">{{ t('author.documentExportTasks.source.revision', { p0: String(selected) }) }}</p>
      <div class="document-export-controls">
        <div class="document-export-format">
          <FsusSelect v-model="format" :disabled="disabled || busy" :options="formats.map(value => ({ value, label: exportFormatLabels[value] }))"
            v-bind="{ 'aria-label': t('author.documentExportTasks.export.format') }" />
        </div>
        <FsusButton size="sm" native-type="button" :disabled="disabled || busy" @click="create">{{ t('author.documentExportTasks.create.export.task') }}</FsusButton>
        <FsusButton variant="ghost" size="sm" native-type="button" :disabled="loading || busy" @click="load">{{ t('author.documentExportTasks.refresh.tasks') }}</FsusButton>
      </div>
      <p v-if="loading && !loaded" class="document-export-note" role="status">{{ t('author.documentExportTasks.loading.export.tasks') }}</p>
      <p v-else-if="loaded && !tasks.length" class="document-export-note" role="status">{{ t('author.documentExportTasks.no.export.tasks.for.this.article') }}</p>
      <FsusAlert :show-icon="false" v-if="listError" :title="listError" tone="danger" :closable="false" />
      <FsusAlert :show-icon="false" v-if="actionError" :title="actionError" tone="danger" :closable="false" />
      <ul v-if="tasks.length" class="document-export-list" :aria-label="t('author.documentExportTasks.recent.export.tasks')">
        <li v-for="task in tasks" :key="task.id">
          <div class="document-export-item__head">
            <strong>{{ t('author.revisionHistory.revision', { p0: String(exportFormatLabels[task.format]), p1: String(task.sourceRevision) }) }}</strong>
            <span class="document-export-item__status" role="status">{{ task.status === 'succeeded' && !downloadable(task) ? t('admin.sessionExpired') : t(states[task.status]) }}</span>
          </div>
          <span v-if="task.failure !== 'none'" class="document-export-item__failure">{{ t(failures[task.failure]) }}</span>
          <div v-if="cancelable(task) || downloadable(task)" class="document-export-item__actions">
            <FsusButton variant="ghost" size="sm" v-if="cancelable(task)" native-type="button" :disabled="busy" @click="cancel(task)">{{ t('author.documentExportTasks.cancel.task') }}</FsusButton>
            <template v-if="downloadable(task)">
              <FsusButton variant="ghost" size="sm" native-type="button" :disabled="busy" @click="download(task)">{{ t('author.documentExportTasks.download.export') }}</FsusButton>
              <FsusButton variant="ghost" size="sm" native-type="button" :disabled="busy" @click="download(task, 'receipt')">{{ t('author.documentExportTasks.download.receipt') }}</FsusButton>
              <FsusButton variant="ghost" size="sm" v-if="hasExportWarnings(task.format)" native-type="button" :disabled="busy" @click="download(task, 'review')">{{ t('author.documentExportTasks.review.formatting', { p0: String(exportFormatLabels[task.format]) }) }}</FsusButton>
            </template>
          </div>
          <div v-if="downloadable(task) && formattingWarnings?.id === task.id" class="document-export-note" role="status">
            <ul v-if="formattingWarnings.items.length" class="document-export-warnings">
              <li v-for="warning in formattingWarnings.items" :key="warning.code">
                {{ documentWarningLabels[warning.code] }} ({{ warning.occurrences }})
              </li>
            </ul>
            <p v-else>{{ t('author.documentExportTasks.no.formatting.warnings.were.reported', { p0: String(exportFormatLabels[task.format]) }) }}</p>
          </div>
        </li>
      </ul>
    </div>
  </details>
</template>

<style scoped>
.document-export-tasks summary { cursor: pointer; }
.document-export-content { display: grid; gap: var(--fsus-space-3); padding-block: var(--fsus-space-2) 0; }
.document-export-content p { margin: 0; }
.document-export-note { font-size: var(--fsus-typography-caption-md-size); line-height: 1.5; color: var(--fsus-color-text-muted); }
.document-export-controls { display: flex; align-items: center; flex-wrap: wrap; gap: var(--fsus-space-2); }
.document-export-format { inline-size: 7.5rem; max-inline-size: 100%; }
.document-export-list { display: grid; gap: var(--fsus-space-2); list-style: none; margin: 0; padding: 0; }
.document-export-list > li { display: grid; gap: var(--fsus-space-1); padding: var(--fsus-space-2) var(--fsus-space-3); border: 1px solid var(--fsus-color-border-lighter); border-radius: var(--fsus-radius-control); background: var(--fsus-page); }
.document-export-item__head { display: flex; flex-wrap: wrap; align-items: center; justify-content: space-between; gap: var(--fsus-space-2); font-size: var(--fsus-typography-caption-md-size); }
.document-export-item__head strong { font-weight: 600; color: var(--fsus-color-text-primary); }
.document-export-item__status { font-size: var(--fsus-typography-caption-sm-size); color: var(--fsus-color-text-muted); }
.document-export-item__failure { font-size: var(--fsus-typography-caption-sm-size); color: var(--fsus-color-status-danger); }
.document-export-item__actions { display: flex; flex-wrap: wrap; gap: var(--fsus-space-1); }
.document-export-warnings { margin: var(--fsus-space-1) 0 0; padding-inline-start: 1.15rem; }
</style>
