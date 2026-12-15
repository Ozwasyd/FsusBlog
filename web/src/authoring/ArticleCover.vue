<script setup lang="ts">
import { computed, onBeforeUnmount, ref, shallowRef, watch } from 'vue'
import {
  FsusAlert, FsusButton, FsusDialog, FsusEmptyState, FsusInlineActions,
  FsusInput, FsusSettingsSection, FsusSkeleton, FsusTag,
} from '@ozwasyd/fsusui'
import { articleMedia } from '../../contracts/article-media'
import { ApiError } from '../../contracts/client'
import {
  finalizeMediaUpload, listMedia, mediaDigest, privateMediaHref, sendMediaPart,
  startMediaUpload, uploadMedia, type MediaUploadState, type PrivateMediaItem,
} from '../../contracts/private-media'
import { WireLimits } from '../../contracts/wire-constants.generated'
import { forgetMediaRecovery, mediaRecovery } from '../mediaUploadRecovery'
import { credentialEpoch } from '../session'
import { t } from '../siteLocale'

const props = defineProps<{
  articleId: number
  revision: bigint
  credential?: string
  canChange: boolean
  validTitle: boolean
  inspectorReady: boolean
  saveCover: (cover: string | null) => Promise<boolean>
}>()

const emit = defineEmits<{ modalChange: [active: boolean] }>()

const fileInput = ref<HTMLInputElement>()
const available = ref(true)
const resumable = ref(false)
const webp = ref(true)
const loadingCover = ref(false)
const loadingLibrary = ref(false)
const working = ref(false)
const uploadState = shallowRef<MediaUploadState>()
const cover = ref<string | null>(null)
const coverImageBroken = ref(false)
const localPreviewUrl = ref('')
const error = ref('')
const libraryOpen = ref(false)
const libraryError = ref('')
const libraryFilter = ref('')
const library = shallowRef<readonly PrivateMediaItem[]>([])
const libraryLoaded = ref(false)
const libraryHasMore = ref(false)
const dragDepth = ref(0)

let loadTask = new AbortController()
let libraryTask = new AbortController()
let uploadTask = new AbortController()

const allowedTypes = computed(() => webp.value
  ? new Set(['image/png', 'image/jpeg', 'image/webp'])
  : new Set(['image/png', 'image/jpeg']))
const acceptTypes = computed(() => webp.value ? 'image/png,image/jpeg,image/webp' : 'image/png,image/jpeg')
const formatSummary = computed(() => webp.value ? 'PNG / JPEG / WebP' : 'PNG / JPEG')
const maxSizeLabel = computed(() => formatBytes(WireLimits.PrivateMediaBytes))
const previewSrc = computed(() => localPreviewUrl.value || (cover.value && !coverImageBroken.value ? privateMediaHref(cover.value) : ''))
const coverItem = computed(() => cover.value ? library.value.find(item => item.id === cover.value) : undefined)
const canInteract = computed(() => available.value && props.canChange && !working.value && !loadingCover.value)
const showTitleHint = computed(() => available.value && !props.validTitle && !working.value)
const uploadStatusText = computed(() => {
  const state = uploadState.value
  if (state) {
    const total = Math.max(1, Math.ceil(state.length / state.partSize))
    return t('author.articleCover.uploadingProgress', { received: state.received.length, total })
  }
  return t('author.articleCover.uploading')
})
const filteredLibrary = computed(() => {
  const query = libraryFilter.value.trim().toLowerCase()
  if (!query) return library.value
  return library.value.filter(item => item.name.toLowerCase().includes(query))
})

function formatLabel(format: PrivateMediaItem['format']): string {
  if (format === 1) return 'PNG'
  if (format === 2) return 'JPEG'
  return 'WebP'
}

function formatBytes(bytes: number): string {
  if (bytes >= 1024 * 1024) {
    const mib = bytes / (1024 * 1024)
    return `${Number.isInteger(mib) ? mib : mib.toFixed(1)} MiB`
  }
  return `${Math.max(1, Math.ceil(bytes / 1024))} KiB`
}

function revokeLocalPreview() {
  if (localPreviewUrl.value) {
    URL.revokeObjectURL(localPreviewUrl.value)
    localPreviewUrl.value = ''
  }
}

function resetLibraryState() {
  libraryTask.abort()
  libraryTask = new AbortController()
  library.value = []
  libraryLoaded.value = false
  libraryHasMore.value = false
  libraryError.value = ''
  loadingLibrary.value = false
}

async function fetchCoverState() {
  loadTask.abort()
  const currentTask = loadTask = new AbortController()
  const signal = currentTask.signal
  const credential = props.credential
  if (!credential || !props.inspectorReady) return

  error.value = ''
  coverImageBroken.value = false
  if (props.articleId <= 0) {
    cover.value = null
    available.value = true
    return
  }

  loadingCover.value = true
  try {
    const state = await articleMedia(props.articleId, props.revision, credential, signal)
    if (signal.aborted) return
    available.value = true
    cover.value = state.cover ?? null
  } catch (reason) {
    if (signal.aborted) return
    if (reason instanceof ApiError && reason.status === 404) {
      available.value = false
      cover.value = null
    } else {
      error.value = t('author.articleCover.loadFailed')
    }
  } finally {
    if (loadTask === currentTask) loadingCover.value = false
  }
}

async function loadLibraryPage(more = false) {
  const credential = props.credential
  if (!credential || loadingLibrary.value || (more && !libraryHasMore.value)) return
  if (!more) {
    libraryTask.abort()
    libraryTask = new AbortController()
  }
  const currentTask = libraryTask
  const signal = currentTask.signal
  loadingLibrary.value = true
  libraryError.value = ''
  try {
    const page = await listMedia(more ? library.value.at(-1) : undefined, signal, credential)
    if (signal.aborted) return
    const prior = more ? library.value : []
    const existing = new Set(prior.map(item => item.id))
    library.value = [...prior, ...page.items.filter(item => !existing.has(item.id))]
    libraryHasMore.value = page.hasMore
    libraryLoaded.value = true
    available.value = true
    resumable.value = page.resumable && Boolean(credential)
    webp.value = page.webp
  } catch (reason) {
    if (signal.aborted) return
    if (reason instanceof ApiError && reason.status === 404) {
      available.value = false
    } else {
      libraryError.value = t('author.articleCover.libraryLoadFailed')
    }
  } finally {
    if (libraryTask === currentTask) loadingLibrary.value = false
  }
}

function setLibraryOpen(open: boolean, force = false) {
  if (working.value && !open && !force) return
  libraryOpen.value = open
  emit('modalChange', open)
  if (open) {
    libraryFilter.value = ''
    libraryError.value = ''
    if (!libraryLoaded.value) void loadLibraryPage(false)
  }
}

function triggerFilePicker() {
  if (!canInteract.value) return
  fileInput.value?.click()
}

function onDragEnter() {
  if (canInteract.value) dragDepth.value++
}

function onDragLeave() {
  if (dragDepth.value > 0) dragDepth.value--
}

function onDrop(event: DragEvent) {
  dragDepth.value = 0
  if (!canInteract.value) return
  const file = event.dataTransfer?.files?.[0]
  if (file) void uploadAndApply(file)
}

function onFileChange(event: Event) {
  if (!(event.target instanceof HTMLInputElement)) return
  const file = event.target.files?.[0]
  event.target.value = ''
  if (file) void uploadAndApply(file)
}

async function uploadResumable(file: File, key: string, currentId: string, signal: AbortSignal): Promise<PrivateMediaItem> {
  const digest = await mediaDigest(file, signal)
  const recovery = await mediaRecovery(file, digest, currentId, key, signal)
  let state = await startMediaUpload({ file, key: recovery.key, digest }, currentId, signal)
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
            const partDigest = await mediaDigest(bytes, partSignal)
            const nextState = await sendMediaPart(file, state, part, bytes, partDigest, currentId, partSignal)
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
  const item = await finalizeMediaUpload(file, state, currentId, signal)
  forgetMediaRecovery(recovery.coordinate)
  return item
}

async function uploadAndApply(file: File) {
  const credential = props.credential
  if (!credential || !canInteract.value) return
  error.value = ''
  if (!allowedTypes.value.has(file.type)) {
    error.value = t('author.articleCover.uploadInvalidFormat', { formats: formatSummary.value })
    return
  }
  if (file.size < 1 || file.size > WireLimits.PrivateMediaBytes) {
    error.value = t('author.articleCover.uploadTooLarge', { maxSize: maxSizeLabel.value })
    return
  }

  uploadTask.abort()
  const currentTask = uploadTask = new AbortController()
  const signal = currentTask.signal
  working.value = true
  uploadState.value = undefined
  revokeLocalPreview()
  localPreviewUrl.value = URL.createObjectURL(file)
  try {
    if (!libraryLoaded.value) {
      const probe = await listMedia(undefined, signal, credential).catch(reason => {
        if (reason instanceof ApiError && reason.status === 404) return null
        return undefined
      })
      if (signal.aborted) return
      if (probe === null) {
        available.value = false
        return
      }
      if (probe) {
        library.value = probe.items
        libraryHasMore.value = probe.hasMore
        libraryLoaded.value = true
        resumable.value = probe.resumable && Boolean(credential)
        webp.value = probe.webp
      }
    }

    const key = crypto.randomUUID()
    const item = resumable.value
      ? await uploadResumable(file, key, credential, signal)
      : await uploadMedia(file, key, signal)
    if (signal.aborted) return
    library.value = [item, ...library.value.filter(previous => previous.id !== item.id)]
    const applied = await props.saveCover(item.id)
    if (signal.aborted) return
    if (applied) {
      cover.value = item.id
      coverImageBroken.value = false
      if (libraryOpen.value) setLibraryOpen(false, true)
    } else {
      error.value = t('author.articleCover.saveFailed')
    }
  } catch (reason) {
    if (signal.aborted) return
    if (reason instanceof ApiError && reason.status === 404) {
      available.value = false
    } else {
      error.value = t('author.articleCover.uploadFailed')
    }
  } finally {
    if (uploadTask === currentTask) {
      working.value = false
      uploadState.value = undefined
      revokeLocalPreview()
    }
  }
}

async function applyLibraryCover(item: PrivateMediaItem) {
  if (!canInteract.value) return
  if (cover.value === item.id) {
    setLibraryOpen(false)
    return
  }
  working.value = true
  error.value = ''
  libraryError.value = ''
  try {
    const applied = await props.saveCover(item.id)
    if (applied) {
      cover.value = item.id
      coverImageBroken.value = false
      setLibraryOpen(false, true)
    } else {
      libraryError.value = t('author.articleCover.saveFailed')
    }
  } finally {
    working.value = false
  }
}

async function removeCover() {
  if (!canInteract.value || !cover.value) return
  working.value = true
  error.value = ''
  try {
    const removed = await props.saveCover(null)
    if (removed) {
      cover.value = null
      coverImageBroken.value = false
    } else {
      error.value = t('author.articleCover.saveFailed')
    }
  } finally {
    working.value = false
  }
}

watch(
  () => [props.articleId, props.revision, props.credential, credentialEpoch.value, props.inspectorReady] as const,
  (next, previous) => {
    const sessionChanged = previous && (next[2] !== previous[2] || next[3] !== previous[3])
    if (sessionChanged) {
      uploadTask.abort()
      resetLibraryState()
      if (libraryOpen.value) setLibraryOpen(false, true)
    }
    if (next[4] && next[2]) {
      void fetchCoverState()
      if (!libraryLoaded.value && next[0] > 0) void loadLibraryPage(false)
    }
  },
  { immediate: true },
)

onBeforeUnmount(() => {
  loadTask.abort()
  libraryTask.abort()
  uploadTask.abort()
  revokeLocalPreview()
  if (libraryOpen.value) emit('modalChange', false)
})
</script>

<template>
  <FsusSettingsSection class="article-cover-section">
    <h3 class="inspector-section-title">{{ t('author.articleCover.title') }}</h3>

    <p v-if="!available" class="cover-note">{{ t('author.articleMedia.the.private.media.library.is.disabled') }}</p>

    <template v-else>
      <input
        ref="fileInput"
        class="cover-file-input"
        type="file"
        :accept="acceptTypes"
        :disabled="!canInteract"
        @change="onFileChange"
      >

      <FsusAlert v-if="error" :title="error" tone="danger" :closable="false" show-icon />
      <p v-if="showTitleHint" class="cover-note" role="status">{{ t('author.articleCover.needTitleHint') }}</p>

      <FsusSkeleton v-if="loadingCover && !previewSrc" :rows="2" animated />

      <div v-else-if="previewSrc" class="cover-preview-card">
        <div class="cover-preview-frame">
          <img
            class="cover-preview-img"
            :src="previewSrc"
            :alt="t('author.articleCover.previewAlt')"
            decoding="async"
            referrerpolicy="no-referrer"
            @error="coverImageBroken = true"
          >
        </div>
        <div v-if="working" class="cover-status" role="status">{{ uploadStatusText }}</div>
        <div v-else class="cover-meta">
          <span v-if="coverItem" class="cover-name">{{ coverItem.name }}</span>
          <span class="cover-hint">{{ t('author.articleCover.publishHint') }}</span>
        </div>
        <div class="cover-actions">
          <FsusButton size="sm" native-type="button" :disabled="!canInteract" @click="triggerFilePicker">
            {{ t('author.articleCover.replaceUpload') }}
          </FsusButton>
          <FsusButton size="sm" variant="ghost" native-type="button" :disabled="!canInteract" @click="setLibraryOpen(true)">
            {{ t('author.articleCover.chooseFromLibrary') }}
          </FsusButton>
          <FsusButton size="sm" variant="ghost" tone="danger" native-type="button" :disabled="!canInteract || !cover" @click="removeCover">
            {{ t('author.articleCover.remove') }}
          </FsusButton>
        </div>
      </div>

      <div v-else class="cover-empty-stack">
        <button
          type="button"
          class="cover-dropzone"
          :class="{ 'is-dragging': dragDepth > 0 }"
          :disabled="!canInteract"
          @click="triggerFilePicker"
          @dragenter.prevent="onDragEnter"
          @dragover.prevent
          @dragleave.prevent="onDragLeave"
          @drop.prevent="onDrop"
        >
          <span class="cover-dropzone-title">{{ working ? uploadStatusText : t('author.articleCover.dropHint') }}</span>
          <span class="cover-dropzone-specs">{{ t('author.articleCover.dropSpecs', { formats: formatSummary, maxSize: maxSizeLabel }) }}</span>
        </button>
        <div class="cover-actions">
          <FsusButton size="sm" variant="ghost" native-type="button" :disabled="!canInteract" @click="setLibraryOpen(true)">
            {{ t('author.articleCover.chooseFromLibrary') }}
          </FsusButton>
        </div>
      </div>

      <FsusDialog
        :open="libraryOpen"
        :title="t('author.articleCover.libraryDialogTitle')"
        teleported
        width="min(46rem, calc(100vw - 2rem))"
        :close-on-escape="!working"
        :close-on-click-backdrop="!working"
        :show-close="!working"
        @update:open="setLibraryOpen"
      >
        <div class="cover-library-dialog">
          <div class="cover-library-toolbar">
            <div class="cover-library-search">
              <FsusInput
                :model-value="libraryFilter"
                :placeholder="t('author.articleCover.librarySearchPlaceholder')"
                clearable
                :disabled="loadingLibrary || working"
                @update:model-value="value => { libraryFilter = String(value) }"
              />
            </div>
            <FsusButton size="sm" variant="ghost" native-type="button" :loading="loadingLibrary" :disabled="working" @click="loadLibraryPage(false)">
              {{ t('account.inboxRefresh') }}
            </FsusButton>
          </div>

          <FsusAlert v-if="libraryError" :title="libraryError" tone="danger" :closable="false" show-icon />

          <FsusSkeleton v-if="loadingLibrary && library.length === 0" :rows="4" animated />

          <FsusEmptyState
            v-else-if="filteredLibrary.length === 0"
            variant="compact"
            :title="libraryFilter.trim() ? t('author.articleCover.libraryEmptyFiltered') : t('author.articleCover.libraryEmpty')"
          >
            <template v-if="!libraryFilter.trim()" #actions>
              <FsusButton size="sm" variant="primary" native-type="button" :disabled="!canInteract" @click="triggerFilePicker">
                {{ t('author.articleCover.uploadAction') }}
              </FsusButton>
            </template>
          </FsusEmptyState>

          <div v-else class="cover-library-grid" role="list">
            <button
              v-for="item in filteredLibrary"
              :key="item.id"
              type="button"
              role="listitem"
              class="cover-library-tile"
              :class="{ 'is-active': cover === item.id }"
              :disabled="!canInteract"
              @click="applyLibraryCover(item)"
            >
              <span class="cover-library-thumb-wrap">
                <img
                  class="cover-library-thumb"
                  :src="privateMediaHref(item.id)"
                  :alt="item.name"
                  loading="lazy"
                  decoding="async"
                  referrerpolicy="no-referrer"
                >
              </span>
              <span class="cover-library-info">
                <span class="cover-library-name-row">
                  <span class="cover-library-name">{{ item.name }}</span>
                  <FsusTag v-if="cover === item.id" size="sm" tone="info">
                    {{ t('author.articleCover.currentBadge') }}
                  </FsusTag>
                </span>
                <span class="cover-library-meta">{{ formatLabel(item.format) }} · {{ item.width }}×{{ item.height }}</span>
              </span>
            </button>
          </div>

          <div v-if="libraryHasMore" class="cover-library-more">
            <FsusButton size="sm" variant="ghost" native-type="button" :loading="loadingLibrary" :disabled="working" @click="loadLibraryPage(true)">
              {{ t('author.articleMedia.load.more.images') }}
            </FsusButton>
          </div>
        </div>

        <template #footer>
          <FsusInlineActions>
            <FsusButton size="sm" variant="ghost" native-type="button" :disabled="!canInteract" @click="triggerFilePicker">
              {{ t('author.articleCover.uploadAction') }}
            </FsusButton>
            <FsusButton size="sm" native-type="button" :disabled="working" @click="setLibraryOpen(false)">
              {{ t('nav.cancel') }}
            </FsusButton>
          </FsusInlineActions>
        </template>
      </FsusDialog>
    </template>
  </FsusSettingsSection>
</template>

<style scoped>
.article-cover-section { display: grid; gap: var(--fsus-space-3); min-inline-size: 0; }
.cover-file-input { position: absolute; inline-size: 1px; block-size: 1px; opacity: 0; pointer-events: none; }
.cover-note, .cover-hint, .cover-status { margin: 0; font-size: var(--fsus-typography-caption-md-size); line-height: 1.5; color: var(--fsus-color-text-muted); }
.cover-preview-card, .cover-empty-stack { display: grid; gap: var(--fsus-space-2); min-inline-size: 0; }
.cover-preview-frame { position: relative; inline-size: 100%; aspect-ratio: 16 / 9; border-radius: var(--fsus-radius-control, 6px); border: 1px solid var(--fsus-color-border-lighter); background: var(--fsus-color-fill-lighter); overflow: clip; }
.cover-preview-img { display: block; inline-size: 100%; block-size: 100%; object-fit: cover; }
.cover-meta { display: grid; gap: 2px; min-inline-size: 0; }
.cover-name { font-size: var(--fsus-typography-caption-md-size); font-weight: 500; color: var(--fsus-color-text-primary); overflow: hidden; text-overflow: ellipsis; white-space: nowrap; }
.cover-actions { display: flex; flex-wrap: wrap; gap: var(--fsus-space-2); align-items: safe center; }

.cover-dropzone {
  display: grid;
  justify-items: center;
  align-content: center;
  gap: var(--fsus-space-1);
  inline-size: 100%;
  min-block-size: 6.5rem;
  padding: var(--fsus-space-4) var(--fsus-space-3);
  border: 1px dashed var(--fsus-color-border-base);
  border-radius: var(--fsus-radius-control, 6px);
  background: var(--fsus-color-fill-lighter);
  color: var(--fsus-color-text-primary);
  font: inherit;
  text-align: center;
  cursor: pointer;
  transition: border-color var(--fsus-motion-control-fast) var(--fsus-motion-standard), background-color var(--fsus-motion-control-fast) var(--fsus-motion-standard);
}
.cover-dropzone:hover:not(:disabled),
.cover-dropzone.is-dragging {
  border-color: var(--fsus-scholarly-blue);
  background: var(--fsus-state-hover-bg);
}
.cover-dropzone:focus-visible { outline: 2px solid var(--fsus-scholarly-blue); outline-offset: 2px; }
.cover-dropzone:disabled { opacity: 0.55; cursor: not-allowed; }
.cover-dropzone-title { font-size: var(--fsus-typography-caption-md-size); font-weight: 500; color: var(--fsus-color-text-primary); }
.cover-dropzone-specs { font-size: var(--fsus-typography-caption-sm-size); color: var(--fsus-color-text-muted); }

.cover-library-dialog { display: grid; gap: var(--fsus-space-3); min-inline-size: 0; }
.cover-library-toolbar { display: flex; flex-wrap: wrap; gap: var(--fsus-space-2); align-items: safe center; }
.cover-library-search { flex: 1 1 14rem; min-inline-size: 0; }
.cover-library-grid {
  display: grid;
  grid-template-columns: repeat(auto-fill, minmax(10.5rem, 1fr));
  gap: var(--fsus-space-3);
  max-block-size: min(56vh, 28rem);
  overflow-y: auto;
  padding: 2px;
}
.cover-library-tile {
  display: grid;
  align-content: start;
  gap: var(--fsus-space-2);
  padding: var(--fsus-space-2);
  border: 1px solid var(--fsus-color-border-lighter);
  border-radius: var(--fsus-radius-control, 6px);
  background: var(--fsus-color-surface-base);
  color: var(--fsus-color-text-primary);
  font: inherit;
  text-align: start;
  cursor: pointer;
  min-inline-size: 0;
  transition: border-color var(--fsus-motion-control-fast) var(--fsus-motion-standard), background-color var(--fsus-motion-control-fast) var(--fsus-motion-standard);
}
.cover-library-tile:hover:not(:disabled) { border-color: var(--fsus-scholarly-blue); background: var(--fsus-state-hover-bg); }
.cover-library-tile.is-active { border-color: var(--fsus-scholarly-blue); background: var(--fsus-state-selected-bg); }
.cover-library-tile:focus-visible { outline: 2px solid var(--fsus-scholarly-blue); outline-offset: 2px; }
.cover-library-tile:disabled { opacity: 0.6; cursor: not-allowed; }
.cover-library-thumb-wrap { position: relative; display: block; inline-size: 100%; aspect-ratio: 16 / 9; border-radius: var(--fsus-radius-control-small, 4px); background: var(--fsus-color-fill-lighter); overflow: clip; }
.cover-library-thumb { display: block; inline-size: 100%; block-size: 100%; object-fit: cover; }
.cover-library-info { display: grid; gap: 2px; min-inline-size: 0; }
.cover-library-name-row { display: flex; align-items: safe center; justify-content: space-between; gap: var(--fsus-space-2); min-inline-size: 0; }
.cover-library-name { font-size: var(--fsus-typography-caption-md-size); font-weight: 500; overflow: hidden; text-overflow: ellipsis; white-space: nowrap; min-inline-size: 0; }
.cover-library-meta { font-size: var(--fsus-typography-caption-sm-size); color: var(--fsus-color-text-muted); font-variant-numeric: tabular-nums; }
.cover-library-more { display: flex; justify-content: center; }

@media (prefers-reduced-motion: reduce) {
  .cover-dropzone, .cover-library-tile { transition-duration: 1ms; }
}
</style>
