<script setup lang="ts">
import type { HTMLAttributes, InputHTMLAttributes } from 'vue'
import { computed, nextTick, onBeforeUnmount, onMounted, ref, shallowRef, watch } from 'vue'
import { RouterLink, useRoute, useRouter } from 'vue-router'
import type { ThemeMode } from '@ozwasyd/fsusui/theme'
import {
  FsusAlert, FsusButton, FsusDialog, FsusEmptyState, FsusIcon, FsusInlineActions,
  FsusInput, FsusPageHeader, FsusProgress, FsusSegmentedControl, FsusSettingsSection,
  FsusSkeleton, FsusTag,
} from '@ozwasyd/fsusui'
import AccountWorkspace from '../AccountWorkspace.vue'
import SiteAuthLayout from '../SiteAuthLayout.vue'
import { adminWorkspaceNavGroups } from '../adminWorkspaceRoutes'
import { createPrivateMediaThumbnails } from '../privateMediaThumbnails'
import { getMediumShortDateTimeFormatter } from '../dateFormatCache'
import { siteLocale, t, type MessageKey } from '../siteLocale'
import { ApiError } from '../../contracts/client'
import {
  cancelMediaUpload, finalizeMediaUpload, listMedia, mediaDate, mediaDigest,
  privateMediaHref, removeMedia, sendMediaPart, startMediaUpload, uploadMedia,
  type MediaUploadState, type PrivateMediaItem,
} from '../../contracts/private-media'
import { forgetMediaRecovery, mediaRecovery } from '../mediaUploadRecovery'
import { currentAuthorSession as currentSession, identityEpoch, invalidateSession, refreshSession, signOut } from '../session'
import { consumeAuthoringSessionPreload, readInitialPrivateMediaPage } from '../workspacePreload'

defineProps<{ themeMode?: ThemeMode }>()
const emit = defineEmits<{ theme: [mode: ThemeMode] }>()

const route = useRoute()
const router = useRouter()
const entries = shallowRef<readonly PrivateMediaItem[]>([])
const selected = shallowRef<{ file: File; key: string; digest?: string; coordinate?: string }>()
const stagedPreviewUrl = ref('')
const uploadState = shallowRef<MediaUploadState>()
const preview = shallowRef<PrivateMediaItem>()
const previewError = ref('')
const pendingRemoval = shallowRef<{ item: PrivateMediaItem; signal: AbortSignal }>()
const error = ref('')
const feedback = ref('')
const available = ref(true)
const resumable = ref(false)
const webp = ref(false)
const hasMore = ref(false)
const working = ref(false)
const loading = ref(false)
const loggingOut = ref(false)
const viewMode = ref<'grid' | 'list'>('grid')
const filterQuery = ref('')
const dragDepth = ref(0)
const heading = ref<HTMLElement>()
const previewDialog = ref<HTMLDialogElement>()
const previewHeading = ref<HTMLElement>()
const fileInput = ref<HTMLInputElement>()
const thumbnails = createPrivateMediaThumbnails()
const date = computed(() => getMediumShortDateTimeFormatter(siteLocale.value))
let scope = new AbortController()
let previewOpener: HTMLElement | null = null
let previewPressedOutside = false

const navGroups = computed(() =>
  adminWorkspaceNavGroups.map(group => ({
    key: group.key,
    label: t(group.label),
    links: group.links.map(({ path, label }) => ({ to: path, label: t(label) })),
  })),
)
const viewOptions = computed(() => [
  { value: 'grid', label: t('media.viewGrid') },
  { value: 'list', label: t('media.viewList') },
])
const filteredEntries = computed(() => {
  const query = filterQuery.value.trim().toLowerCase()
  if (!query) return entries.value
  return entries.value.filter(item => item.name.toLowerCase().includes(query))
})
const countLabel = computed(() => {
  const count = entries.value.length
  if (count === 0) return ''
  if (hasMore.value) return t('media.countMore', { count })
  return count === 1 ? t('media.countOne') : t('media.count', { count })
})
const uploadPercent = computed(() => {
  const state = uploadState.value
  if (!state) return 0
  if (state.reserved) return 100
  const total = Math.max(1, Math.ceil(state.length / state.partSize))
  return Math.floor(state.received.length * 100 / total)
})
const previewIndex = computed(() =>
  preview.value ? filteredEntries.value.findIndex(item => item.id === preview.value?.id) : -1,
)
const canStepPreview = computed(() => previewIndex.value !== -1 && filteredEntries.value.length > 1)
const acceptTypes = computed(() => (webp.value ? 'image/png,image/jpeg,image/webp' : 'image/png,image/jpeg'))
const filterInputAttrs = { id: 'private-media-filter', type: 'search' } satisfies InputHTMLAttributes
const previewTriggerAttrs = { 'data-media-preview-trigger': '' } as HTMLAttributes
const previewDialogAttrs = { closedby: 'any' } as HTMLAttributes

function bindThumbnailStage(id: string, element: unknown) {
  thumbnails.observe(id, element instanceof Element ? element : null)
}

function formatLabel(format: PrivateMediaItem['format']): string {
  if (format === 1) return 'PNG'
  if (format === 2) return 'JPEG'
  return 'WebP'
}

function fileFormatLabel(file: File): string {
  if (file.type === 'image/png') return 'PNG'
  if (file.type === 'image/jpeg') return 'JPEG'
  if (file.type === 'image/webp') return 'WebP'
  const extension = file.name.split('.').pop()?.trim()
  return extension ? extension.toUpperCase() : 'IMG'
}

function formatBytes(bytes: number): string {
  if (bytes >= 1024 * 1024) {
    const mib = bytes / (1024 * 1024)
    return `${mib.toFixed(mib >= 10 ? 1 : 2)} MiB`
  }
  return `${Math.max(1, Math.ceil(bytes / 1024))} KiB`
}

function revokeStagedPreview() {
  if (stagedPreviewUrl.value) {
    URL.revokeObjectURL(stagedPreviewUrl.value)
    stagedPreviewUrl.value = ''
  }
}

function stageFile(file?: File) {
  revokeStagedPreview()
  selected.value = file ? { file, key: crypto.randomUUID() } : undefined
  if (file && file.type.startsWith('image/')) {
    stagedPreviewUrl.value = URL.createObjectURL(file)
  }
  uploadState.value = undefined
  error.value = ''
  feedback.value = ''
}

function clearSelection() {
  revokeStagedPreview()
  uploadState.value = undefined
  selected.value = undefined
  if (fileInput.value) fileInput.value.value = ''
}

function current(signal: AbortSignal) {
  return scope.signal === signal && !signal.aborted && currentSession.value?.canAuthor && currentSession.value.expiresAt > Date.now()
}

function failure(reason: unknown, signal: AbortSignal, message: MessageKey) {
  if (!current(signal)) return
  if (reason instanceof ApiError && reason.status === 401) invalidateSession()
  else if (reason instanceof ApiError && reason.status === 404 && message === 'account.message109') available.value = false
  else error.value = t(message)
}

async function load(more = false) {
  const signal = scope.signal
  if (!current(signal) || loading.value || (more && !hasMore.value)) return
  loading.value = true
  error.value = ''
  try {
    const page = await listMedia(more ? entries.value.at(-1) : undefined, signal)
    if (!current(signal)) return
    const prior = more ? entries.value : []
    const existing = new Set(prior.map(item => item.id))
    const next = [...prior, ...page.items.filter(item => !existing.has(item.id))]
    entries.value = next
    if (!more) thumbnails.prune(new Set(next.map(item => item.id)))
    hasMore.value = page.hasMore
    available.value = true
    resumable.value = page.resumable && Boolean(currentSession.value?.siteSessionId)
    webp.value = page.webp
  } catch (reason) { failure(reason, signal, 'account.message109') }
  finally { if (current(signal)) loading.value = false }
}

function choose(event: Event) {
  if (!(event.target instanceof HTMLInputElement)) return
  stageFile(event.target.files?.[0])
}

function onDropzoneClick(event: MouseEvent) {
  if (working.value || selected.value) return
  const target = event.target instanceof Element ? event.target : null
  if (target?.closest('label, button, input, a')) return
  fileInput.value?.click()
}

function onDragEnter() {
  if (!working.value) dragDepth.value++
}

function onDragLeave() {
  if (dragDepth.value > 0) dragDepth.value--
}

function onDrop(event: DragEvent) {
  dragDepth.value = 0
  if (working.value) return
  const file = event.dataTransfer?.files?.[0]
  if (file) stageFile(file)
}

async function upload() {
  const signal = scope.signal
  const input = selected.value
  if (!input || !current(signal) || working.value || loading.value) return
  working.value = true
  error.value = ''
  feedback.value = ''
  try {
    const currentId = currentSession.value?.siteSessionId
    const item = resumable.value && currentId
      ? await uploadResumable(input, currentId, signal)
      : await uploadMedia(input.file, input.key, signal)
    if (!current(signal)) return
    entries.value = [item, ...entries.value.filter(previous => previous.id !== item.id)]
    if (input.coordinate) forgetMediaRecovery(input.coordinate)
    clearSelection()
    feedback.value = t('account.message98')
  } catch (reason) {
    const state = uploadState.value
    const invalidImage = reason instanceof ApiError && reason.status === 400 && state &&
      state.received.length === Math.ceil(state.length / state.partSize)
    failure(reason, signal, state && !invalidImage
      ? 'account.message99'
      : webp.value ? 'account.message100'
        : 'account.message101')
  }
  finally { if (current(signal)) working.value = false }
}

async function uploadResumable(input: NonNullable<typeof selected.value>, currentId: string, signal: AbortSignal) {
  const file = input.file
  input.digest ??= await mediaDigest(file, signal)
  if (!input.coordinate) {
    const saved = await mediaRecovery(file, input.digest, currentId, input.key, signal)
    input.coordinate = saved.coordinate
    input.key = saved.key
  }
  let state = await startMediaUpload({ file, key: input.key, digest: input.digest }, currentId, signal)
  signal.throwIfAborted()
  uploadState.value = state
  if (!state.reserved) {
    const count = Math.ceil(file.size / state.partSize)
    const received = new Set(state.received)
    const pendingParts: number[] = []
    for (let part = 0; part < count; part++) {
      if (!received.has(part)) pendingParts.push(part)
    }
    if (pendingParts.length > 0) {
      // Bounded 3-way concurrent part hashing + upload over HTTP/2/3 multiplexed streams!
      const uploadCtrl = new AbortController()
      const partSignal = AbortSignal.any([signal, uploadCtrl.signal])
      const workers = Math.min(3, pendingParts.length)
      let cursor = 0
      try {
        await Promise.all(Array.from({ length: workers }, async () => {
          while (cursor < pendingParts.length) {
            const part = pendingParts[cursor++]
            partSignal.throwIfAborted()
            const offset = part * state.partSize
            const bytes = file.slice(offset, Math.min(file.size, offset + state.partSize), 'application/octet-stream')
            const digest = await mediaDigest(bytes, partSignal)
            const nextState = await sendMediaPart(file, state, part, bytes, digest, currentId, partSignal)
            partSignal.throwIfAborted()
            if (nextState.received.length >= state.received.length) {
              state = nextState
              uploadState.value = state
            }
          }
        }))
      } finally {
        uploadCtrl.abort()
      }
    }
  }
  return finalizeMediaUpload(file, state, currentId, signal)
}

async function cancelUpload() {
  const state = uploadState.value
  const identity = currentSession.value?.siteSessionId
  const signal = scope.signal
  if (!state || state.asset || !identity || !current(signal) || working.value) return
  working.value = true
  try {
    await cancelMediaUpload(state, identity, signal)
    if (!current(signal)) return
    if (selected.value?.coordinate) forgetMediaRecovery(selected.value.coordinate)
    clearSelection()
    error.value = ''
    feedback.value = t('account.message102')
  } catch (reason) { failure(reason, signal, 'account.message103') }
  finally { if (current(signal)) working.value = false }
}

function remove(item: PrivateMediaItem) {
  const signal = scope.signal
  if (!current(signal) || working.value || loading.value) return
  working.value = true
  pendingRemoval.value = { item, signal }
}

function cancelRemoval() {
  const pending = pendingRemoval.value
  if (!pending) return
  pendingRemoval.value = undefined
  if (current(pending.signal)) working.value = false
}

async function confirmRemoval() {
  const pending = pendingRemoval.value
  if (!pending || !current(pending.signal)) return
  const { item, signal } = pending
  pendingRemoval.value = undefined
  thumbnails.evict(item.id)
  try {
    await removeMedia(item.id, signal)
    if (!current(signal)) return
    entries.value = entries.value.filter(value => value.id !== item.id)
    if (preview.value?.id === item.id) closePreviewElement()
    feedback.value = t('account.message107')
    await nextTick()
    if (current(signal)) heading.value?.focus()
  } catch (reason) { failure(reason, signal, 'account.message108') }
  finally { if (current(signal)) working.value = false }
}

function closePreviewElement() {
  if (previewDialog.value?.open) previewDialog.value.close()
  preview.value = undefined
  previewError.value = ''
}

function openPreview(item: PrivateMediaItem, opener?: HTMLElement | null) {
  previewOpener = opener ?? (document.activeElement instanceof HTMLElement ? document.activeElement : null)
  previewError.value = ''
  preview.value = item
  void nextTick(() => {
    const dialog = previewDialog.value
    if (dialog && !dialog.open) dialog.showModal()
    previewHeading.value?.focus({ preventScroll: true })
  })
}

function openPreviewFromStage(item: PrivateMediaItem, event: MouseEvent) {
  const card = event.currentTarget instanceof Element ? event.currentTarget.closest('li') : null
  const button = card?.querySelector<HTMLElement>('[data-media-preview-trigger]') ?? null
  openPreview(item, button)
}

function closePreview() {
  closePreviewElement()
  void nextTick(() => (previewOpener?.isConnected ? previewOpener : heading.value)?.focus({ preventScroll: true }))
}

function onPreviewNativeClose() {
  if (!preview.value) return
  preview.value = undefined
  previewError.value = ''
  void nextTick(() => (previewOpener?.isConnected ? previewOpener : heading.value)?.focus({ preventScroll: true }))
}

function pointerOutsideDialog(event: PointerEvent): boolean {
  const dialog = previewDialog.value
  if (!dialog) return false
  const rect = dialog.getBoundingClientRect()
  return event.clientX < rect.left || event.clientX > rect.right || event.clientY < rect.top || event.clientY > rect.bottom
}

function onPreviewPointerDown(event: PointerEvent) {
  previewPressedOutside = pointerOutsideDialog(event)
}

function onPreviewPointerUp(event: PointerEvent) {
  const shouldClose = previewPressedOutside && pointerOutsideDialog(event)
  previewPressedOutside = false
  if (shouldClose && preview.value) closePreview()
}

function stepPreview(delta: -1 | 1) {
  if (!canStepPreview.value) return
  const list = filteredEntries.value
  const nextIndex = (previewIndex.value + delta + list.length) % list.length
  previewError.value = ''
  preview.value = list[nextIndex]
}

function onPreviewKeydown(event: KeyboardEvent) {
  if (event.metaKey || event.ctrlKey || event.altKey) return
  if (event.key === 'ArrowLeft') {
    event.preventDefault()
    stepPreview(-1)
  } else if (event.key === 'ArrowRight') {
    event.preventDefault()
    stepPreview(1)
  }
}

function onPreviewImageError() {
  previewError.value = t('account.message97')
  error.value = t('account.message97')
}

async function logOut() {
  if (loggingOut.value || scope.signal.aborted) return
  loggingOut.value = true
  try {
    await signOut(scope.signal)
    if (!scope.signal.aborted) await router.replace({ name: 'home' })
  } catch {
    if (!scope.signal.aborted) error.value = t('admin.logoutUnconfirmed')
  } finally {
    loggingOut.value = false
  }
}

const preloadedAuth = consumeAuthoringSessionPreload()
const initialMedia = readInitialPrivateMediaPage()
let usedInitialMedia = false
watch(identityEpoch, () => {
  scope.abort()
  scope = new AbortController()
  thumbnails.reset()
  closePreviewElement()
  pendingRemoval.value = undefined
  clearSelection()
  filterQuery.value = ''
  dragDepth.value = 0
  working.value = false
  loading.value = false
  feedback.value = ''
  error.value = ''
  if (!usedInitialMedia && initialMedia && currentSession.value?.canAuthor) {
    usedInitialMedia = true
    entries.value = [...initialMedia.items]
    hasMore.value = initialMedia.hasMore
    available.value = true
    resumable.value = initialMedia.resumable && Boolean(currentSession.value?.siteSessionId)
    webp.value = initialMedia.webp
    return
  }
  entries.value = []
  hasMore.value = false
  resumable.value = false
  webp.value = false
  if (currentSession.value?.canAuthor) void load()
}, { immediate: true, flush: 'sync' })

onMounted(() => {
  if (!preloadedAuth) void refreshSession(scope.signal).catch(() => {})
})
onBeforeUnmount(() => {
  scope.abort()
  revokeStagedPreview()
  thumbnails.dispose()
})
</script>

<template>
  <AccountWorkspace
    v-if="currentSession?.canAuthor"
    home="/"
    :label="t('admin.menu')"
    :groups="navGroups"
    surface="task"
    :theme-mode="themeMode"
    @theme="emit('theme', $event)"
  >
    <template #actions="{ drawer }">
      <FsusButton :variant="drawer ? 'default' : 'ghost'" :loading="loggingOut" @click="logOut">{{ t('admin.logout') }}</FsusButton>
    </template>
    <main class="media-page" tabindex="-1">
      <FsusPageHeader
        :title="t('nav.assets')"
        :subtitle="t('media.subtitle')"
        v-bind="({ 'data-fsus-density': 'compact' }) as HTMLAttributes"
      />
      <FsusAlert v-if="!available" tone="info" :title="t('account.message81')" :closable="false" show-icon />
      <template v-else>
        <FsusSettingsSection
          :title="t('account.message82')"
          :description="webp ? t('account.message83') : t('account.message84')"
          v-bind="({ 'data-fsus-density': 'compact' }) as HTMLAttributes"
        >
          <form class="media-upload-form" @submit.prevent="upload">
            <div
              class="media-dropzone"
              :class="{ 'is-dragover': dragDepth > 0, 'is-staged': !!selected, 'is-disabled': working }"
              @click="onDropzoneClick"
              @dragenter.prevent="onDragEnter"
              @dragover.prevent
              @dragleave.prevent="onDragLeave"
              @drop.prevent="onDrop"
            >
              <input
                id="private-media-file"
                ref="fileInput"
                class="media-file-input"
                type="file"
                :accept="acceptTypes"
                :disabled="working"
                @change="choose"
              />
              <div v-if="!selected" class="media-dropzone-empty">
                <span class="media-dropzone-icon" aria-hidden="true">
                  <FsusIcon name="upload" :size="20" decorative />
                </span>
                <div class="media-dropzone-copy">
                  <p class="media-dropzone-prompt">{{ dragDepth > 0 ? t('media.dropActive') : t('media.dropHint') }}</p>
                  <div class="media-dropzone-trigger-row">
                    <label for="private-media-file" class="media-picker-label">{{ t('account.message85') }}</label>
                    <span class="media-dropzone-formats">{{ webp ? 'PNG · JPEG · WebP' : 'PNG · JPEG' }} · ≤ 20 MiB</span>
                  </div>
                </div>
              </div>
              <div v-else class="media-staged">
                <div class="media-staged-thumb" aria-hidden="true">
                  <img v-if="stagedPreviewUrl" :src="stagedPreviewUrl" alt="" decoding="async" />
                  <FsusIcon v-else name="file-image" :size="20" decorative />
                </div>
                <div class="media-staged-meta">
                  <p class="media-staged-name" :title="selected.file.name">{{ selected.file.name }}</p>
                  <div class="media-staged-specs">
                    <FsusTag size="sm" tone="neutral">{{ fileFormatLabel(selected.file) }}</FsusTag>
                    <span>{{ formatBytes(selected.file.size) }}</span>
                  </div>
                </div>
                <div class="media-staged-controls">
                  <label for="private-media-file" class="media-picker-label" :class="{ 'is-disabled': working }">{{ t('account.message85') }}</label>
                  <FsusButton
                    v-if="!working && !uploadState"
                    native-type="button"
                    size="sm"
                    variant="ghost"
                    @click="clearSelection"
                  >
                    {{ t('media.clearSelection') }}
                  </FsusButton>
                </div>
              </div>
            </div>

            <div class="media-upload-footer">
              <p v-if="resumable" class="media-help">{{ t('account.message88') }}</p>
              <span v-else aria-hidden="true" />
              <FsusInlineActions class="media-upload-actions" v-bind="({ 'data-fsus-density': 'compact' }) as HTMLAttributes">
                <FsusButton
                  v-if="uploadState && !uploadState.asset && !working"
                  native-type="button"
                  variant="ghost"
                  @click="cancelUpload"
                >
                  {{ t('account.message87') }}
                </FsusButton>
                <FsusButton
                  native-type="submit"
                  variant="primary"
                  :disabled="!selected || loading"
                  :loading="working"
                >
                  {{ t('account.message86') }}
                </FsusButton>
              </FsusInlineActions>
            </div>
          </form>

          <div v-if="uploadState" class="media-progress">
            <div class="media-progress-head">
              <span v-if="uploadState.reserved">{{ t('account.message89') }}</span>
              <span v-else>{{ t('account.uploadParts', { received: uploadState.received.length, total: Math.ceil(uploadState.length / uploadState.partSize) }) }}</span>
              <span class="media-progress-pct">{{ uploadPercent }}%</span>
            </div>
            <FsusProgress :percentage="uploadPercent" :show-text="false" />
          </div>
        </FsusSettingsSection>

        <FsusAlert v-if="error" tone="danger" :title="error" :closable="false" show-icon />
        <p v-if="feedback" class="media-status" role="status">
          <span class="media-status-icon" aria-hidden="true">
            <FsusIcon name="circle-check" :size="16" decorative />
          </span>
          <span>{{ feedback }}</span>
        </p>

        <section class="media-library" aria-labelledby="media-list" :aria-busy="loading">
          <header class="media-toolbar">
            <div class="media-toolbar-heading">
              <h2 id="media-list" ref="heading" tabindex="-1">{{ t('account.message90') }}</h2>
              <span v-if="countLabel" class="media-count">{{ countLabel }}</span>
            </div>
            <div class="media-toolbar-controls" :class="{ 'has-filters': entries.length > 0 }">
              <div v-if="entries.length > 0" class="media-filter-field">
                <label for="private-media-filter" class="media-label">{{ t('media.filterLabel') }}</label>
                <FsusInput
                  :model-value="filterQuery"
                  size="sm"
                  clearable
                  :placeholder="t('media.filterPlaceholder')"
                  v-bind="filterInputAttrs"
                  @update:model-value="value => filterQuery = String(value)"
                />
              </div>
              <FsusSegmentedControl
                v-if="entries.length > 0"
                :model-value="viewMode"
                :options="viewOptions"
                v-bind="({ 'aria-label': t('media.viewMode') }) as HTMLAttributes"
                @update:model-value="value => viewMode = value === 'list' ? 'list' : 'grid'"
              />
              <FsusButton variant="ghost" size="sm" :disabled="working" :loading="loading" @click="load()">
                {{ t('account.inboxRefresh') }}
              </FsusButton>
            </div>
          </header>

          <div v-if="loading && !entries.length" class="media-skeleton-grid" aria-hidden="true">
            <div v-for="index in 6" :key="index" class="media-skeleton-card">
              <div class="media-skeleton-stage" />
              <div class="media-skeleton-body">
                <FsusSkeleton :rows="2" animated />
              </div>
            </div>
          </div>

          <FsusEmptyState
            v-else-if="!entries.length && !error"
            :title="t('account.message92')"
            :description="t('media.emptyDescription')"
          />

          <FsusEmptyState
            v-else-if="entries.length && !filteredEntries.length"
            :title="t('media.filterEmpty', { query: filterQuery.trim() })"
          >
            <FsusButton variant="ghost" @click="filterQuery = ''">{{ t('media.filterClear') }}</FsusButton>
          </FsusEmptyState>

          <ul v-else-if="viewMode === 'grid' && filteredEntries.length" class="media-grid" role="list">
            <li v-for="item in filteredEntries" :key="item.id" class="media-card">
              <div
                :ref="el => bindThumbnailStage(item.id, el)"
                class="media-card-stage"
                aria-hidden="true"
                @click="openPreviewFromStage(item, $event)"
              >
                <img
                  v-if="thumbnails.urls[item.id]"
                  :src="thumbnails.urls[item.id]"
                  alt=""
                  decoding="async"
                  class="media-card-thumb"
                />
                <span v-else class="media-card-placeholder">
                  <FsusIcon name="picture-filled" :size="24" decorative />
                </span>
                <span class="media-format-badge">{{ formatLabel(item.format) }}</span>
              </div>
              <div class="media-card-body">
                <p class="media-card-name" :title="item.name">{{ item.name }}</p>
                <p class="media-card-meta">
                  <span>{{ item.width }} × {{ item.height }}</span>
                  <span aria-hidden="true">·</span>
                  <span>{{ formatBytes(item.length) }}</span>
                </p>
                <time class="media-card-time" :datetime="mediaDate(item.createdAtMs).toISOString()">
                  {{ date.format(mediaDate(item.createdAtMs)) }}
                </time>
              </div>
              <div class="media-card-actions">
                <FsusButton
                  variant="ghost"
                  size="sm"
                  v-bind="previewTriggerAttrs"
                  @click="openPreview(item)"
                >
                  {{ t('account.message93') }}<span class="media-label"> {{ item.name }}</span>
                </FsusButton>
                <FsusButton
                  variant="ghost"
                  size="sm"
                  tone="danger"
                  :disabled="working || loading"
                  @click="remove(item)"
                >
                  {{ t('account.message94') }}<span class="media-label"> {{ item.name }}</span>
                </FsusButton>
              </div>
            </li>
          </ul>

          <ul v-else-if="filteredEntries.length" class="media-list" role="list">
            <li v-for="item in filteredEntries" :key="item.id" class="media-row">
              <div
                :ref="el => bindThumbnailStage(item.id, el)"
                class="media-row-stage"
                aria-hidden="true"
                @click="openPreviewFromStage(item, $event)"
              >
                <img
                  v-if="thumbnails.urls[item.id]"
                  :src="thumbnails.urls[item.id]"
                  alt=""
                  decoding="async"
                  class="media-row-thumb"
                />
                <FsusIcon v-else name="picture-filled" :size="18" decorative />
              </div>
              <div class="media-row-info">
                <div class="media-row-title">
                  <strong :title="item.name">{{ item.name }}</strong>
                  <FsusTag size="sm" tone="neutral">{{ formatLabel(item.format) }}</FsusTag>
                </div>
                <p class="media-row-meta">
                  <span>{{ item.width }} × {{ item.height }}</span>
                  <span aria-hidden="true">·</span>
                  <span>{{ formatBytes(item.length) }}</span>
                  <span aria-hidden="true">·</span>
                  <time :datetime="mediaDate(item.createdAtMs).toISOString()">{{ date.format(mediaDate(item.createdAtMs)) }}</time>
                </p>
              </div>
              <div class="media-row-actions">
                <FsusButton
                  variant="ghost"
                  size="sm"
                  v-bind="previewTriggerAttrs"
                  @click="openPreview(item)"
                >
                  {{ t('account.message93') }}<span class="media-label"> {{ item.name }}</span>
                </FsusButton>
                <FsusButton
                  variant="ghost"
                  size="sm"
                  tone="danger"
                  :disabled="working || loading"
                  @click="remove(item)"
                >
                  {{ t('account.message94') }}<span class="media-label"> {{ item.name }}</span>
                </FsusButton>
              </div>
            </li>
          </ul>

          <div v-if="hasMore" class="media-more">
            <FsusButton variant="default" :loading="loading" :disabled="working" @click="load(true)">
              {{ t('account.message95') }}
            </FsusButton>
          </div>
        </section>

        <dialog
          ref="previewDialog"
          class="media-preview-dialog"
          aria-labelledby="media-preview"
          v-bind="previewDialogAttrs"
          @cancel.prevent="closePreview()"
          @close="onPreviewNativeClose"
          @pointerdown="onPreviewPointerDown"
          @pointerup="onPreviewPointerUp"
          @keydown="onPreviewKeydown"
        >
          <div v-if="preview" class="media-preview-shell">
            <header class="media-preview-header">
              <div class="media-preview-heading">
                <h2 id="media-preview" ref="previewHeading" tabindex="-1">{{ preview.name }}</h2>
              </div>
              <div class="media-preview-header-actions">
                <FsusButton variant="ghost" size="sm" @click="closePreview">{{ t('account.message96') }}</FsusButton>
              </div>
            </header>
            <div class="media-preview-stage">
              <FsusAlert v-if="previewError" tone="danger" :title="previewError" :closable="false" show-icon />
              <img
                v-else
                :key="preview.id"
                :src="privateMediaHref(preview.id)"
                :alt="preview.name"
                class="media-preview-image"
                @error="onPreviewImageError"
              />
            </div>
            <footer class="media-preview-footer">
              <div class="media-preview-meta">
                <FsusTag size="sm" tone="neutral">{{ formatLabel(preview.format) }}</FsusTag>
                <span class="media-preview-specs">
                  <span>{{ t('media.dimensions', { width: preview.width, height: preview.height }) }}</span>
                  <span aria-hidden="true">·</span>
                  <span>{{ formatBytes(preview.length) }}</span>
                </span>
                <time class="media-preview-time" :datetime="mediaDate(preview.createdAtMs).toISOString()">{{ date.format(mediaDate(preview.createdAtMs)) }}</time>
              </div>
              <div v-if="canStepPreview" class="media-preview-nav">
                <FsusButton variant="ghost" size="sm" @click="stepPreview(-1)">{{ t('media.prevImage') }}</FsusButton>
                <span class="media-preview-counter">
                  {{ t('media.previewPosition', { current: previewIndex + 1, total: filteredEntries.length }) }}
                </span>
                <FsusButton variant="ghost" size="sm" @click="stepPreview(1)">{{ t('media.nextImage') }}</FsusButton>
              </div>
            </footer>
          </div>
        </dialog>

        <FsusDialog
          :open="!!pendingRemoval"
          :title="t('account.message104')"
          width="min(28rem, calc(100vw - 2rem))"
          :close-on-click-backdrop="false"
          @update:open="open => { if (!open) cancelRemoval() }"
        >
          <div v-if="pendingRemoval" class="media-removal-body">
            <div class="media-removal-summary">
              <div class="media-removal-thumb" aria-hidden="true">
                <img
                  v-if="thumbnails.urls[pendingRemoval.item.id]"
                  :src="thumbnails.urls[pendingRemoval.item.id]"
                  alt=""
                  decoding="async"
                />
                <FsusIcon v-else name="file-image" :size="20" decorative />
              </div>
              <div class="media-removal-info">
                <p class="media-removal-name">{{ pendingRemoval.item.name }}</p>
                <p class="media-removal-meta">
                  {{ formatLabel(pendingRemoval.item.format) }} · {{ pendingRemoval.item.width }} × {{ pendingRemoval.item.height }} · {{ formatBytes(pendingRemoval.item.length) }}
                </p>
              </div>
            </div>
            <FsusAlert
              tone="warning"
              :title="t('account.deleteImageConfirm', { name: pendingRemoval.item.name })"
              :closable="false"
              show-icon
            />
          </div>
          <template #footer>
            <FsusInlineActions v-bind="({ 'data-fsus-density': 'compact' }) as HTMLAttributes">
              <FsusButton variant="ghost" @click="cancelRemoval">{{ t('nav.cancel') }}</FsusButton>
              <FsusButton variant="danger" @click="confirmRemoval">{{ t('account.message105') }}</FsusButton>
            </FsusInlineActions>
          </template>
        </FsusDialog>
      </template>
    </main>
  </AccountWorkspace>
  <SiteAuthLayout v-else :theme-mode="themeMode" @theme="emit('theme', $event)">
    <main class="media-auth-gate" tabindex="-1">
      <FsusPageHeader :title="t('nav.assets')" />
      <FsusEmptyState :title="t('account.message79')">
        <RouterLink v-if="!currentSession" class="media-login-link" :to="{ name: 'login', query: { redirect: route.fullPath } }">
          {{ t('page.login') }}
        </RouterLink>
      </FsusEmptyState>
    </main>
  </SiteAuthLayout>
</template>

<style scoped>
.media-page {
  display: grid;
  gap: var(--fsus-space-5);
  min-inline-size: 0;
}

.media-auth-gate {
  display: grid;
  gap: var(--fsus-space-5);
}

.media-login-link {
  display: inline-flex;
  align-items: center;
  justify-content: center;
  min-block-size: var(--fsus-control-height);
  padding-inline: var(--fsus-space-4);
  border-radius: var(--fsus-radius-control);
  background: var(--fsus-ink);
  color: var(--fsus-paper);
  font-size: var(--fsus-typography-body-md-size);
  font-weight: var(--fsus-typography-weight-medium);
  text-decoration: none;
  transition: background-color var(--fsus-motion-control) var(--fsus-motion-standard);
}

.media-login-link:hover {
  background: var(--fsus-scholarly-blue);
  color: var(--fsus-primitive-color-white);
}

/* Upload dropzone */
.media-upload-form {
  display: grid;
  gap: var(--fsus-space-3);
}

.media-dropzone {
  position: relative;
  border: 1px dashed var(--fsus-border);
  border-radius: var(--fsus-radius-panel);
  background: var(--fsus-page);
  padding: var(--fsus-space-4);
  cursor: pointer;
  transition:
    border-color var(--fsus-motion-control) var(--fsus-motion-standard),
    background-color var(--fsus-motion-control) var(--fsus-motion-standard);
}

.media-dropzone:hover:not(.is-disabled),
.media-dropzone.is-dragover:not(.is-disabled) {
  border-color: var(--fsus-scholarly-blue);
  background: color-mix(in srgb, var(--fsus-scholarly-blue) 5%, var(--fsus-paper));
}

.media-dropzone.is-staged {
  border-style: solid;
  border-color: var(--fsus-color-border-light);
  background: var(--fsus-paper);
  cursor: default;
}

.media-dropzone.is-disabled {
  cursor: not-allowed;
}

.media-dropzone:has(.media-file-input:focus-visible) {
  outline: 2px solid var(--fsus-scholarly-blue);
  outline-offset: 2px;
}

.media-file-input {
  position: absolute;
  inset-inline-start: 0;
  inset-block-start: 0;
  inline-size: 1px;
  block-size: 1px;
  margin: -1px;
  padding: 0;
  border: 0;
  overflow: hidden;
  clip-path: inset(50%);
  white-space: nowrap;
}

.media-dropzone-empty {
  display: flex;
  flex-wrap: wrap;
  align-items: center;
  gap: var(--fsus-space-4);
}

.media-dropzone-icon {
  display: inline-flex;
  align-items: center;
  justify-content: center;
  flex: none;
  inline-size: 40px;
  block-size: 40px;
  border: 1px solid var(--fsus-color-border-lighter);
  border-radius: var(--fsus-radius-control);
  background: var(--fsus-paper);
  color: var(--fsus-color-text-muted);
}

.media-dropzone-copy {
  display: grid;
  gap: var(--fsus-space-2);
  flex: 1 1 14rem;
  min-inline-size: 0;
}

.media-dropzone-prompt {
  margin: 0;
  color: var(--fsus-color-text-primary);
  font-size: var(--fsus-typography-body-md-size);
  font-weight: var(--fsus-typography-weight-medium);
  line-height: 1.45;
}

.media-dropzone-trigger-row {
  display: flex;
  flex-wrap: wrap;
  align-items: center;
  gap: var(--fsus-space-2) var(--fsus-space-3);
}

.media-dropzone-formats {
  color: var(--fsus-color-text-quiet);
  font-size: var(--fsus-typography-caption-md-size);
  font-variant-numeric: tabular-nums;
}

.media-picker-label {
  display: inline-flex;
  align-items: center;
  justify-content: center;
  min-block-size: var(--fsus-control-height-action);
  padding-inline: var(--fsus-space-3);
  border: 1px solid var(--fsus-border);
  border-radius: var(--fsus-radius-control);
  background: var(--fsus-paper);
  color: var(--fsus-color-text-primary);
  font-size: var(--fsus-typography-body-md-size);
  font-weight: var(--fsus-typography-weight-medium);
  line-height: 1;
  cursor: pointer;
  transition:
    border-color var(--fsus-motion-control) var(--fsus-motion-standard),
    color var(--fsus-motion-control) var(--fsus-motion-standard),
    background-color var(--fsus-motion-control) var(--fsus-motion-standard);
}

.media-picker-label:hover:not(.is-disabled) {
  border-color: var(--fsus-scholarly-blue);
  color: var(--fsus-scholarly-blue);
}

.media-picker-label.is-disabled {
  pointer-events: none;
  color: var(--fsus-color-text-decorative);
  border-color: var(--fsus-disabled-border);
  background: var(--fsus-color-fill-light);
}

.media-staged {
  display: flex;
  flex-wrap: wrap;
  align-items: center;
  gap: var(--fsus-space-3);
}

.media-staged-thumb {
  display: flex;
  align-items: center;
  justify-content: center;
  flex: none;
  inline-size: 56px;
  block-size: 56px;
  overflow: hidden;
  border: 1px solid var(--fsus-color-border-lighter);
  border-radius: var(--fsus-radius-control);
  background: var(--fsus-color-surface-raised);
  color: var(--fsus-color-text-quiet);
}

.media-staged-thumb img {
  display: block;
  inline-size: 100%;
  block-size: 100%;
  object-fit: contain;
}

.media-staged-meta {
  display: grid;
  gap: var(--fsus-space-1);
  flex: 1 1 12rem;
  min-inline-size: 0;
}

.media-staged-name {
  margin: 0;
  color: var(--fsus-color-text-primary);
  font-size: var(--fsus-typography-body-md-size);
  font-weight: var(--fsus-typography-weight-medium);
  line-height: 1.4;
  overflow-wrap: anywhere;
}

.media-staged-specs {
  display: flex;
  flex-wrap: wrap;
  align-items: center;
  gap: var(--fsus-space-2);
  color: var(--fsus-color-text-quiet);
  font-size: var(--fsus-typography-caption-md-size);
  font-variant-numeric: tabular-nums;
}

.media-staged-controls {
  display: flex;
  flex-wrap: wrap;
  align-items: center;
  gap: var(--fsus-space-2);
}

.media-upload-footer {
  display: flex;
  flex-wrap: wrap;
  align-items: center;
  justify-content: space-between;
  gap: var(--fsus-space-3);
}

.media-help {
  margin: 0;
  flex: 1 1 16rem;
  color: var(--fsus-color-text-quiet);
  font-size: var(--fsus-typography-caption-md-size);
  line-height: 1.5;
}

.media-upload-actions {
  margin-inline-start: auto;
}

.media-progress {
  display: grid;
  gap: var(--fsus-space-2);
  margin-block-start: var(--fsus-space-3);
  padding: var(--fsus-space-3);
  border: 1px solid var(--fsus-color-border-lighter);
  border-radius: var(--fsus-radius-control);
  background: var(--fsus-page);
}

.media-progress-head {
  display: flex;
  align-items: center;
  justify-content: space-between;
  gap: var(--fsus-space-2);
  color: var(--fsus-color-text-muted);
  font-size: var(--fsus-typography-caption-md-size);
}

.media-progress-pct {
  color: var(--fsus-color-text-primary);
  font-weight: var(--fsus-typography-weight-medium);
  font-variant-numeric: tabular-nums;
}

/* Status feedback */
.media-status {
  display: flex;
  align-items: center;
  gap: var(--fsus-space-2);
  margin: 0;
  padding: var(--fsus-space-3) var(--fsus-space-4);
  border: 1px solid var(--fsus-color-border-lighter);
  border-inline-start: 3px solid var(--fsus-component-link-success-color);
  border-radius: var(--fsus-radius-control);
  background: var(--fsus-paper);
  color: var(--fsus-color-text-primary);
  font-size: var(--fsus-typography-body-md-size);
}

.media-status-icon {
  display: inline-flex;
  align-items: center;
  flex: none;
  color: var(--fsus-component-link-success-color);
}

/* Library section & toolbar */
.media-library {
  display: grid;
  gap: var(--fsus-space-4);
  min-inline-size: 0;
}

.media-toolbar {
  display: flex;
  flex-wrap: wrap;
  align-items: center;
  justify-content: space-between;
  gap: var(--fsus-space-3);
  padding-block-end: var(--fsus-space-3);
  border-block-end: 1px solid var(--fsus-color-border-lighter);
}

.media-toolbar-heading {
  display: flex;
  flex-wrap: wrap;
  align-items: baseline;
  gap: var(--fsus-space-2);
  min-inline-size: 0;
}

.media-toolbar-heading h2 {
  margin: 0;
  font-size: var(--fsus-typography-heading-sm-size);
  line-height: 1.3;
}

.media-count {
  color: var(--fsus-color-text-quiet);
  font-size: var(--fsus-typography-caption-md-size);
  font-variant-numeric: tabular-nums;
}

.media-toolbar-controls {
  display: flex;
  flex-wrap: nowrap;
  align-items: center;
  gap: var(--fsus-space-2);
  min-inline-size: 0;
}

.media-filter-field {
  flex: 0 1 13.5rem;
  inline-size: 13.5rem;
  max-inline-size: 100%;
  min-inline-size: 0;
}

/* Thumbnail checkerboard backdrop for transparent PNG/WebP assets */
.media-card-stage,
.media-row-stage,
.media-preview-stage,
.media-removal-thumb {
  --fsusblog-media-checker: color-mix(in srgb, var(--fsus-border) 28%, transparent);
  background-color: var(--fsus-color-surface-raised);
  background-image:
    linear-gradient(45deg, var(--fsusblog-media-checker) 25%, transparent 25%),
    linear-gradient(-45deg, var(--fsusblog-media-checker) 25%, transparent 25%),
    linear-gradient(45deg, transparent 75%, var(--fsusblog-media-checker) 75%),
    linear-gradient(-45deg, transparent 75%, var(--fsusblog-media-checker) 75%);
  background-size: 16px 16px;
  background-position: 0 0, 0 8px, 8px -8px, -8px 0;
}

/* Grid view */
.media-grid,
.media-skeleton-grid {
  display: grid;
  grid-template-columns: repeat(auto-fill, minmax(min(100%, 14.5rem), 1fr));
  gap: var(--fsus-space-4);
  margin: 0;
  padding: 0;
  list-style: none;
}

.media-card,
.media-skeleton-card {
  display: grid;
  grid-template-rows: auto 1fr auto;
  min-inline-size: 0;
  overflow: hidden;
  border: 1px solid var(--fsus-color-border-lighter);
  border-radius: var(--fsus-radius-panel);
  background: var(--fsus-paper);
  transition: border-color var(--fsus-motion-control) var(--fsus-motion-standard);
}

.media-card:hover {
  border-color: var(--fsus-border);
}

.media-card-stage {
  position: relative;
  display: flex;
  align-items: center;
  justify-content: center;
  aspect-ratio: 16 / 10;
  padding: var(--fsus-space-2);
  border-block-end: 1px solid var(--fsus-color-border-lighter);
  cursor: pointer;
  overflow: hidden;
}

.media-card-thumb {
  display: block;
  max-inline-size: 100%;
  max-block-size: 100%;
  object-fit: contain;
}

.media-card-placeholder {
  display: inline-flex;
  align-items: center;
  justify-content: center;
  color: var(--fsus-color-text-decorative);
}

.media-format-badge {
  position: absolute;
  inset-block-start: var(--fsus-space-2);
  inset-inline-end: var(--fsus-space-2);
  padding: 2px var(--fsus-space-2);
  border: 1px solid var(--fsus-color-border-lighter);
  border-radius: var(--fsus-radius-control-small);
  background: var(--fsus-surface-overlay);
  color: var(--fsus-color-text-muted);
  font-family: var(--fsus-typography-family-monospace);
  font-size: var(--fsus-typography-caption-sm-size);
  font-weight: var(--fsus-typography-weight-medium);
  line-height: 1.3;
  letter-spacing: 0.02em;
  pointer-events: none;
}

.media-card-body {
  display: grid;
  align-content: start;
  gap: var(--fsus-space-1);
  padding: var(--fsus-space-3);
  min-inline-size: 0;
}

.media-card-name {
  margin: 0;
  color: var(--fsus-color-text-primary);
  font-size: var(--fsus-typography-body-md-size);
  font-weight: var(--fsus-typography-weight-medium);
  line-height: 1.4;
  display: -webkit-box;
  -webkit-line-clamp: 2;
  -webkit-box-orient: vertical;
  overflow: hidden;
  overflow-wrap: anywhere;
}

.media-card-meta {
  display: flex;
  flex-wrap: wrap;
  align-items: center;
  gap: var(--fsus-space-1);
  margin: 0;
  color: var(--fsus-color-text-quiet);
  font-size: var(--fsus-typography-caption-md-size);
  font-variant-numeric: tabular-nums;
  line-height: 1.4;
}

.media-card-time {
  color: var(--fsus-color-text-quiet);
  font-size: var(--fsus-typography-caption-sm-size);
  font-variant-numeric: tabular-nums;
  line-height: 1.4;
}

.media-card-actions {
  display: flex;
  align-items: center;
  justify-content: space-between;
  gap: var(--fsus-space-2);
  padding: var(--fsus-space-2) var(--fsus-space-3);
  border-block-start: 1px solid var(--fsus-color-border-lighter);
}

.media-skeleton-stage {
  aspect-ratio: 16 / 10;
  background: var(--fsus-color-fill-light);
  border-block-end: 1px solid var(--fsus-color-border-lighter);
}

.media-skeleton-body {
  padding: var(--fsus-space-3);
}

/* List view (FsusUI data-region: 1px border, 12px panel radius, flat internal rows) */
.media-list {
  margin: 0;
  padding: 0;
  list-style: none;
  border: 1px solid var(--fsus-color-border-lighter);
  border-radius: var(--fsus-radius-panel);
  background: var(--fsus-paper);
  overflow: hidden;
}

.media-row {
  display: flex;
  flex-wrap: wrap;
  align-items: center;
  gap: var(--fsus-space-3);
  padding: var(--fsus-space-3) var(--fsus-space-4);
  border-block-end: 1px solid var(--fsus-color-border-lighter);
  transition: background-color var(--fsus-motion-control-fast) var(--fsus-motion-standard);
}

.media-row:last-child {
  border-block-end: 0;
}

.media-row:hover {
  background: var(--fsus-color-fill-extra-light);
}

.media-row-stage {
  display: flex;
  align-items: center;
  justify-content: center;
  flex: none;
  inline-size: 64px;
  block-size: 44px;
  padding: 2px;
  border: 1px solid var(--fsus-color-border-lighter);
  border-radius: var(--fsus-radius-control-small);
  color: var(--fsus-color-text-decorative);
  cursor: pointer;
  overflow: hidden;
}

.media-row-thumb {
  display: block;
  max-inline-size: 100%;
  max-block-size: 100%;
  object-fit: contain;
}

.media-row-info {
  display: grid;
  gap: var(--fsus-space-1);
  flex: 1 1 14rem;
  min-inline-size: 0;
}

.media-row-title {
  display: flex;
  flex-wrap: wrap;
  align-items: center;
  gap: var(--fsus-space-2);
  min-inline-size: 0;
}

.media-row-title strong {
  color: var(--fsus-color-text-primary);
  font-size: var(--fsus-typography-body-md-size);
  font-weight: var(--fsus-typography-weight-medium);
  overflow-wrap: anywhere;
}

.media-row-meta {
  display: flex;
  flex-wrap: wrap;
  align-items: center;
  gap: var(--fsus-space-1);
  margin: 0;
  color: var(--fsus-color-text-quiet);
  font-size: var(--fsus-typography-caption-md-size);
  font-variant-numeric: tabular-nums;
}

.media-row-actions {
  display: flex;
  flex-wrap: wrap;
  align-items: center;
  gap: var(--fsus-space-2);
  margin-inline-start: auto;
}

.media-more {
  display: flex;
  justify-content: center;
  padding-block-start: var(--fsus-space-2);
}

/* Native <dialog> lightbox */
.media-preview-dialog {
  inline-size: min(56rem, calc(100vw - 2rem));
  max-inline-size: calc(100vw - 2rem);
  max-block-size: calc(100dvh - 2rem);
  margin: auto;
  padding: 0;
  border: 1px solid var(--fsus-border);
  border-radius: var(--fsus-radius-panel);
  background: var(--fsus-surface-overlay);
  color: var(--fsus-ink);
  box-shadow: var(--fsus-shadow-floating);
  overflow: hidden;
}

.media-preview-dialog[open] {
  display: flex;
  flex-direction: column;
}

.media-preview-dialog:modal {
  overscroll-behavior: contain;
}

.media-preview-dialog::backdrop {
  background: var(--fsus-component-overlay-scrim);
  overflow: hidden;
  overscroll-behavior: contain;
}

.media-preview-shell {
  display: grid;
  grid-template-rows: auto minmax(0, 1fr) auto;
  max-block-size: calc(100dvh - 2rem);
  min-inline-size: 0;
}

.media-preview-header {
  display: flex;
  align-items: center;
  justify-content: space-between;
  gap: var(--fsus-space-3);
  padding: var(--fsus-space-4) var(--fsus-space-6);
  border-block-end: 1px solid var(--fsus-color-border-lighter);
}

.media-preview-heading {
  min-inline-size: 0;
}

.media-preview-heading h2 {
  margin: 0;
  font-size: var(--fsus-typography-heading-sm-size);
  line-height: 1.35;
  overflow-wrap: anywhere;
}

.media-preview-heading h2:focus {
  outline: none;
}

.media-preview-heading h2:focus-visible {
  outline: 2px solid var(--fsus-scholarly-blue);
  outline-offset: 4px;
  border-radius: var(--fsus-radius-control-small);
}

.media-preview-header-actions {
  flex: none;
}

.media-preview-stage {
  display: flex;
  align-items: center;
  justify-content: center;
  min-block-size: min(20rem, 48dvh);
  padding: var(--fsus-space-5);
  overflow: auto;
}

.media-preview-image {
  display: block;
  max-inline-size: 100%;
  max-block-size: min(62dvh, 38rem);
  object-fit: contain;
  border-radius: var(--fsus-radius-control-small);
}

.media-preview-footer {
  display: flex;
  flex-wrap: wrap;
  align-items: center;
  justify-content: space-between;
  gap: var(--fsus-space-3);
  padding: var(--fsus-space-3) var(--fsus-space-6);
  border-block-start: 1px solid var(--fsus-color-border-lighter);
  background: var(--fsus-paper);
}

.media-preview-meta {
  display: flex;
  flex-wrap: wrap;
  align-items: center;
  gap: var(--fsus-space-2) var(--fsus-space-3);
  color: var(--fsus-color-text-quiet);
  font-size: var(--fsus-typography-caption-md-size);
  font-variant-numeric: tabular-nums;
}

.media-preview-specs {
  display: inline-flex;
  align-items: center;
  gap: var(--fsus-space-1);
}

.media-preview-time {
  color: var(--fsus-color-text-quiet);
}

.media-preview-nav {
  display: flex;
  align-items: center;
  gap: var(--fsus-space-2);
}

.media-preview-counter {
  color: var(--fsus-color-text-muted);
  font-size: var(--fsus-typography-caption-md-size);
  font-variant-numeric: tabular-nums;
}

/* Delete confirmation summary */
.media-removal-body {
  display: grid;
  gap: var(--fsus-space-3);
}

.media-removal-summary {
  display: flex;
  align-items: center;
  gap: var(--fsus-space-3);
  padding: var(--fsus-space-3);
  border: 1px solid var(--fsus-color-border-lighter);
  border-radius: var(--fsus-radius-control);
  background: var(--fsus-page);
}

.media-removal-thumb {
  display: flex;
  align-items: center;
  justify-content: center;
  flex: none;
  inline-size: 52px;
  block-size: 40px;
  padding: 2px;
  border: 1px solid var(--fsus-color-border-lighter);
  border-radius: var(--fsus-radius-control-small);
  color: var(--fsus-color-text-decorative);
  overflow: hidden;
}

.media-removal-thumb img {
  display: block;
  max-inline-size: 100%;
  max-block-size: 100%;
  object-fit: contain;
}

.media-removal-info {
  display: grid;
  gap: var(--fsus-space-1);
  min-inline-size: 0;
}

.media-removal-name {
  margin: 0;
  color: var(--fsus-color-text-primary);
  font-size: var(--fsus-typography-body-md-size);
  font-weight: var(--fsus-typography-weight-medium);
  overflow-wrap: anywhere;
}

.media-removal-meta {
  margin: 0;
  color: var(--fsus-color-text-quiet);
  font-size: var(--fsus-typography-caption-md-size);
  font-variant-numeric: tabular-nums;
}

.media-label {
  position: absolute;
  inline-size: 1px;
  block-size: 1px;
  clip-path: inset(50%);
  overflow: hidden;
  white-space: nowrap;
}

@media (max-width: 767px), (pointer: coarse) {
  .media-picker-label {
    min-block-size: var(--fsus-control-height);
  }
}

@media (max-width: 767px) {
  .media-toolbar-controls.has-filters {
    flex-wrap: wrap;
    inline-size: 100%;
  }

  .media-filter-field {
    flex: 1 1 100%;
    inline-size: 100%;
  }
}

@media (max-width: 639px) {
  .media-upload-actions {
    inline-size: 100%;
    margin-inline-start: 0;
  }

  .media-row {
    padding: var(--fsus-space-3);
  }

  .media-row-actions {
    inline-size: 100%;
    margin-inline-start: 0;
    justify-content: flex-end;
  }

  .media-preview-dialog {
    inline-size: calc(100vw - 1rem);
    max-inline-size: calc(100vw - 1rem);
    max-block-size: calc(100dvh - 1rem);
  }

  .media-preview-shell {
    max-block-size: calc(100dvh - 1rem);
  }

  .media-preview-header,
  .media-preview-footer {
    padding-inline: var(--fsus-space-4);
  }

  .media-preview-stage {
    padding: var(--fsus-space-3);
  }
}

@media (prefers-reduced-motion: reduce) {
  .media-login-link,
  .media-dropzone,
  .media-picker-label,
  .media-card,
  .media-row {
    transition-duration: 1ms !important;
  }
}
</style>
