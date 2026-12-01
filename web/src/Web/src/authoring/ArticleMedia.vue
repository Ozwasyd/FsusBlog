<script setup lang="ts">
import { t } from '../siteLocale'
import { computed, nextTick, onBeforeUnmount, ref, shallowReactive, shallowRef, watch } from 'vue'
import { RouterLink } from 'vue-router'
import { FsusButton, FsusCheckbox, FsusSelect, FsusSettingsSection } from '@ozwasyd/fsusui'
import { ApiError } from '../../../Contracts/client'
import { articleMedia, privateArticlePreview, type ArticleAttachment, type AttachmentEdit } from '../../../Contracts/article-media'
import type { PublishImagesSelection } from '../../../Contracts/published-media'
import { credentialEpoch } from '../session'
import { createDocumentExportTask } from '../../../Contracts/document-export-tasks'
import { listMedia, type PrivateMediaItem } from '../../../Contracts/private-media'
import { maxDocumentExportImages } from '../../../Contracts/markdown-export'
import MarkdownExportControl from './MarkdownExportControl.vue'

const props = defineProps<{ articleId: number; revision: bigint; credential?: string; canChange: boolean; canPublish: boolean }>()
const emit = defineEmits<{ save: [edit: AttachmentEdit]; publishImages: [selection: PublishImagesSelection] }>()
const available = ref(true)
const expanded = ref(false)
const pending = ref(false)
const error = ref('')
const cover = ref<string | null>();
const attached = shallowRef<readonly ArticleAttachment[]>([])
const library = shallowRef<readonly PrivateMediaItem[]>([])
const more = ref(false)
const selected = ref<string>()
const publishEnabled = ref(false)
const publishCoverEnabled = ref(false)
const publicationSelection = shallowRef<readonly string[]>([])
const confirmation = shallowRef<PublishImagesSelection>()
const confirmationHeading = ref<HTMLElement>()
const reviewButton = ref<InstanceType<typeof FsusButton>>()
const preview = shallowRef<{ id: string; path: string; type: string }>()
const previewFormats = ['html', 'epub', 'docx'] as const
const batchFormats = { html: 'HTML', epub: 'EPUB', docx: 'Word', pdf: 'PDF' } as const
const pdfAvailable = document.head.querySelector<HTMLMetaElement>('meta[name="fsus-pdf-export"]')?.content === '1'
type BatchFormat = keyof typeof batchFormats
const imageExports = shallowReactive(new Map<string, { id: string; queued?: boolean }>())
const exportSelection = shallowRef<readonly string[]>([])
const documentTasks = document.head.querySelector<HTMLMetaElement>('meta[name="fsus-document-export-tasks"]')?.content === '1'
const savedImages = computed(() => attached.value.filter(asset => exportSelection.value.includes(asset.id)).map(asset => asset.id).join(','))
const exportKey = (format: BatchFormat, images: string) => `${format}:${images}`
const queued = (format: BatchFormat, images: string) => imageExports.get(exportKey(format, images))?.queued
const exportDisabled = computed(() => pending.value || !props.credential)
const options = computed(() => library.value.filter(asset => !attached.value.some(entry => entry.id === asset.id)))
let task = new AbortController()

function current(signal: AbortSignal) { return task.signal === signal && !signal.aborted }
function label(id: string) { return library.value.find(asset => asset.id === id)?.name ?? id }

async function mediaRequest(failure: () => string, work: (signal: AbortSignal, credential: string) => Promise<void>) {
  const signal = task.signal
  const credential = props.credential
  if (!credential) return
  pending.value = true
  try {
    await work(signal, credential)
  } catch {
    if (current(signal)) error.value = failure()
  } finally {
    if (current(signal)) pending.value = false
  }
}

function load() {
  return mediaRequest(() => t('author.articleMedia.private.attachments.could.not.be.loaded'), async (signal, credential) => {
    // A single disabled library response distinguishes configuration from draft concurrency errors.
    const page = await listMedia(undefined, signal, credential).catch(error => {
      if (error instanceof ApiError && error.status === 404) return null
      throw error
    })
    if (!current(signal)) return
    if (!page) { available.value = false; return }
    const existing = await articleMedia(props.articleId, props.revision, credential, signal)
    if (!current(signal)) return
    library.value = page.items
    more.value = page.hasMore
    attached.value = existing.entries
    cover.value = existing.cover
    if (existing.entries.length <= maxDocumentExportImages) exportSelection.value = existing.entries.map(asset => asset.id)
    publishEnabled.value = existing.publishImages
    publishCoverEnabled.value = existing.publishCover
    error.value = ''
  })
}

function loadMore() {
  if (!more.value || pending.value) return
  return mediaRequest(() => t('author.articleMedia.the.next.page.of.private.images.could.not.be'), async (signal, credential) => {
    const page = await listMedia(library.value.at(-1), signal, credential)
    if (!current(signal)) return
    const known = new Set(library.value.map(item => item.id))
    library.value = [...library.value, ...page.items.filter(item => !known.has(item.id))]
    more.value = page.hasMore
    error.value = ''
  })
}

function openPreview(id: string) {
  if (pending.value) return
  return mediaRequest(() => t('author.articleMedia.private.preview.expired.try.again.from.the.current.draft'), async (signal, credential) => {
    const state = await articleMedia(props.articleId, props.revision, credential, signal)
    const pair = state.entries.find(entry => entry.id === id)
    if (!current(signal)) return
    if (!pair) throw new Error('Missing attachment')
    const bytes = await privateArticlePreview(pair.ticket, signal)
    if (!current(signal)) return
    closePreview()
    preview.value = { id, path: URL.createObjectURL(bytes), type: bytes.type }
    error.value = ''
  })
}

function queueDocument(format: BatchFormat, images: string) {
  const { articleId: article, revision, credential } = props
  if (!images || !credential || pending.value || queued(format, images)) return
  const key = exportKey(format, images)
  const id = imageExports.get(key)?.id ?? crypto.randomUUID()
  imageExports.set(key, { id })
  return mediaRequest(() => t('author.articleMedia.queue.failed', { format: batchFormats[format] }), async (signal, credential) => {
    error.value = ''
    await createDocumentExportTask({ id, article, revision, sourceRevision: revision, format }, credential, signal, images)
    if (current(signal)) imageExports.set(key, { id, queued: true })
  })
}

function toggleExport(id: string, checked: boolean) {
  if (pending.value || !props.credential) return
  const next = new Set(exportSelection.value)
  if (checked && next.size < maxDocumentExportImages) next.add(id)
  if (!checked) next.delete(id)
  exportSelection.value = [...next]
}

function togglePublication(id: string, checked: boolean) {
  if (!publishEnabled.value || !props.canPublish || pending.value || confirmation.value) return
  const next = new Set(publicationSelection.value)
  if (checked) next.add(id)
  else next.delete(id)
  publicationSelection.value = [...next]
}

async function reviewPublication() {
  const { articleId, revision, credential, canPublish } = props
  if (!credential || !publishEnabled.value || !canPublish || pending.value || !publicationSelection.value.length) return
  confirmation.value = { articleId, revision, credential, assets: publicationSelection.value.slice() }
  await nextTick()
  confirmationHeading.value?.focus()
}

async function cancelPublication() {
  confirmation.value = undefined
  await nextTick()
  if (reviewButton.value?.$el instanceof HTMLElement) reviewButton.value.$el.focus()
}

function publishSelection() {
  const selection = confirmation.value
  if (!selection || !publishEnabled.value || !props.canPublish || pending.value) return
  confirmation.value = undefined
  publicationSelection.value = []
  emit('publishImages', selection)
}

function closePreview() {
  if (preview.value) URL.revokeObjectURL(preview.value.path)
  preview.value = undefined
}

watch([() => props.articleId, () => props.revision, () => props.credential, credentialEpoch, expanded], (next, previous) => {
  const sameSessionArticle = Boolean(
    previous
    && next[0] === previous[0]
    && next[2] === previous[2]
    && next[3] === previous[3]
    && next[4] && previous[4],
  )
  task.abort()
  task = new AbortController()
  attached.value = []
  cover.value = undefined
  imageExports.clear()
  exportSelection.value = []
  selected.value = undefined
  publicationSelection.value = []
  confirmation.value = undefined
  publishEnabled.value = false
  publishCoverEnabled.value = false
  closePreview()
  // Preserve the current author's media list across same-article revision reloads
  // so FsusSelect stays mounted instead of stranding a leaving teleported listbox.
  if (!sameSessionArticle) {
    library.value = []
    more.value = false
  }
  pending.value = false
  error.value = ''
  available.value = true
  if (expanded.value) void load()
}, { flush: 'sync' })
watch(() => props.canPublish, enabled => { if (!enabled) confirmation.value = undefined }, { flush: 'sync' })
onBeforeUnmount(() => {
  task.abort()
  closePreview()
})
</script>

<template>
  <FsusSettingsSection>
    <h3 class="inspector-section-title">{{ t('author.articleMedia.private.attachments') }}</h3>
    <div class="media-toggle">
      <FsusButton native-type="button" size="sm" :disabled="pending" v-bind="{ 'aria-expanded': expanded }" @click="expanded = !expanded">
        {{ expanded ? t('author.articleMedia.hide.private.attachments') : t('author.articleMedia.manage.private.attachments') }}
      </FsusButton>
    </div>
    <Transition name="media-disclosure">
      <div v-if="expanded" class="media-disclosure">
        <div class="media-disclosure__inner">
          <p v-if="!available" class="media-note">{{ t('author.articleMedia.the.private.media.library.is.disabled') }}</p>
          <template v-else>
            <p v-if="error" class="media-error" role="alert">{{ error }}</p>
            <ul v-if="attached.length" class="attachment-list">
              <li v-for="asset in attached" :key="asset.id" class="attachment-card">
                <div class="attachment-card__head">
                  <span class="attachment-card__name">{{ label(asset.id) }}</span>
                  <span v-if="cover === asset.id" class="attachment-card__badge">{{ t('author.articleMedia.draft.cover') }}</span>
                </div>
                <div class="attachment-card__buttons">
                  <FsusButton variant="ghost" size="sm" v-if="cover !== undefined" native-type="button" :disabled="pending || !canChange"
                    @click="emit('save', { cover: cover === asset.id ? null : asset.id })">
                    {{ cover === asset.id ? t('author.articleMedia.remove.draft.cover') : t('author.articleMedia.use.cover', { name: label(asset.id) }) }}
                  </FsusButton>
                  <FsusButton variant="ghost" size="sm" native-type="button" :disabled="pending" @click="openPreview(asset.id)">{{ t('author.articleMedia.preview', { p0: String(label(asset.id)) }) }}</FsusButton>
                  <FsusButton variant="ghost" size="sm" native-type="button" :disabled="pending || !canChange" @click="emit('save', { assetId: asset.id, attach: false })">{{ t('author.articleMedia.detach', { p0: String(label(asset.id)) }) }}</FsusButton>
                </div>
                <div v-if="attached.length > 1 || publishEnabled" class="attachment-card__checks">
                  <FsusCheckbox v-if="attached.length > 1" :model-value="exportSelection.includes(asset.id)"
                    :disabled="exportDisabled || (exportSelection.length >= maxDocumentExportImages && !exportSelection.includes(asset.id))"
                    @update:model-value="value => toggleExport(asset.id, value === true)">{{ t('author.articleMedia.include.in.exports', { p0: String(label(asset.id)) }) }}</FsusCheckbox>
                  <FsusCheckbox v-if="publishEnabled" :model-value="publicationSelection.includes(asset.id)"
                    :disabled="pending || !canPublish || !!confirmation"
                    @update:model-value="value => togglePublication(asset.id, value === true)">{{ t('author.articleMedia.publish', { p0: String(label(asset.id)) }) }}</FsusCheckbox>
                </div>
              </li>
            </ul>
            <p v-else-if="!pending" class="media-note">{{ t('author.articleMedia.no.images.are.attached.to.this.revision') }}</p>
            <p v-if="attached.length > maxDocumentExportImages" class="media-note">{{ t('author.articleMedia.select.up.to.saved.images.for.export', { p0: String(maxDocumentExportImages) }) }}</p>
            <div v-if="savedImages && (attached.length > 1 || pdfAvailable)" class="attachment-actions" role="region" :aria-label="t('author.articleMedia.export.selected.images')">
              <template v-for="(label, format) in batchFormats" :key="format">
                <template v-if="format === 'pdf' ? pdfAvailable : attached.length > 1">
                  <MarkdownExportControl size="sm" :article="articleId" :revision="revision" :selected="revision" :format="format"
                    :attachment="savedImages" :disabled="exportDisabled" />
                  <FsusButton v-if="documentTasks" size="sm" native-type="button"
                    :disabled="exportDisabled || queued(format, savedImages)" @click="queueDocument(format, savedImages)">
                    {{ queued(format, savedImages) ? t('author.articleMedia.saved.images.added', { format: label }) : t('author.articleMedia.queue.saved.images', { format: label }) }}
                  </FsusButton>
                </template>
              </template>
            </div>
            <div v-if="publishEnabled && attached.length" class="publication-actions">
              <FsusButton v-if="!confirmation" ref="reviewButton" size="sm" native-type="button"
                :disabled="pending || !canPublish || !publicationSelection.length" @click="reviewPublication">{{ t('author.articleMedia.review.image.publication') }}</FsusButton>
              <section v-else :aria-label="t('author.articleMedia.confirm.image.publication')" class="publication-confirmation">
                <h3 ref="confirmationHeading" tabindex="-1">{{ t('author.articleMedia.publish.selected.images') }}</h3>
                <p class="media-note">{{ t('author.articleMedia.anyone.can.download.these.images.after.publication.withdrawing') }}</p>
                <ul>
                  <li v-for="asset in confirmation.assets" :key="asset">
                    {{ label(asset) }}<span v-if="publishCoverEnabled && asset === cover"> {{ t('author.articleMedia.article.cover') }}</span>
                  </li>
                </ul>
                <div class="attachment-actions">
                  <FsusButton size="sm" variant="primary" native-type="button" :disabled="pending || !canPublish" @click="publishSelection">{{ t('author.articleMedia.publish.article.with.selected.images') }}</FsusButton>
                  <FsusButton size="sm" native-type="button" @click="cancelPublication">{{ t('author.articleMedia.cancel.image.publication') }}</FsusButton>
                </div>
              </section>
            </div>
            <div v-if="options.length" class="attachment-picker">
              <FsusSelect v-model="selected" :disabled="pending || !canChange" :placeholder="t('author.articleMedia.choose.a.private.image')"
                :options="options.map(option => ({ value: option.id, label: option.name }))"
                v-bind="{ 'aria-label': t('author.articleMedia.choose.a.private.image') }" />
              <FsusButton v-if="selected" size="sm" native-type="button" :disabled="pending || !canChange" @click="emit('save', { assetId: selected, attach: true })">{{ t('author.articleMedia.attach.image') }}</FsusButton>
            </div>
            <div class="media-footer">
              <FsusButton variant="ghost" size="sm" v-if="more" native-type="button" :disabled="pending" @click="loadMore">{{ t('author.articleMedia.load.more.images') }}</FsusButton>
              <RouterLink class="media-library-link" to="/admin/assets">{{ t('author.articleMedia.open.asset.library') }}</RouterLink>
            </div>
            <div v-if="preview" class="attachment-preview">
              <FsusButton variant="ghost" size="sm" native-type="button" @click="closePreview">{{ t('author.articleMedia.close.image.preview') }}</FsusButton>
              <img :src="preview.path" :alt="label(preview.id)" @error="error = t('author.articleMedia.preview.expired.again')" />
              <div class="attachment-actions">
                <template v-for="format in previewFormats" :key="format">
                  <MarkdownExportControl v-if="format !== 'docx' || preview.type === 'image/png' || preview.type === 'image/jpeg'"
                    size="sm" :article="articleId" :revision="revision" :selected="revision" :format="format"
                    :attachment="preview.id" :disabled="exportDisabled" />
                  <FsusButton v-if="format === 'html' && documentTasks" size="sm" native-type="button"
                    :disabled="exportDisabled || queued(format, preview.id)" @click="queueDocument(format, preview.id)">
                    {{ queued(format, preview.id) ? t('author.articleMedia.html.task.added') : t('author.articleMedia.queue.html.with.this.image') }}
                  </FsusButton>
                </template>
              </div>
            </div>
          </template>
        </div>
      </div>
    </Transition>
  </FsusSettingsSection>
</template>

<style scoped>
.media-toggle { display: flex; }
.media-disclosure { display: grid; grid-template-rows: 1fr; opacity: 1; }
.media-disclosure__inner { display: grid; gap: var(--fsus-space-3); min-block-size: 0; min-inline-size: 0; overflow: hidden; }
.media-disclosure-enter-active, .media-disclosure-leave-active { transition: grid-template-rows var(--fsus-motion-control, 220ms) var(--fsus-motion-emphasized, cubic-bezier(0.2, 0, 0, 1)), opacity var(--fsus-motion-control-fast, 140ms) var(--fsus-motion-standard, ease); }
.media-disclosure-enter-from, .media-disclosure-leave-to { grid-template-rows: 0fr; opacity: 0; }
@media (prefers-reduced-motion: reduce) {
  .media-disclosure-enter-active, .media-disclosure-leave-active { transition: opacity 100ms ease; }
  .media-disclosure-enter-from, .media-disclosure-leave-to { grid-template-rows: 1fr; }
}
.media-note { margin: 0; font-size: var(--fsus-typography-caption-md-size); line-height: 1.5; color: var(--fsus-color-text-muted); }
.media-error { margin: 0; font-size: var(--fsus-typography-caption-md-size); line-height: 1.5; color: var(--fsus-color-status-danger); }
.attachment-list { display: grid; gap: var(--fsus-space-2); margin: 0; padding: 0; list-style: none; min-inline-size: 0; max-inline-size: 100%; }
.attachment-card { display: grid; gap: var(--fsus-space-2); padding: var(--fsus-space-3); border: 1px solid var(--fsus-color-border-lighter); border-radius: var(--fsus-radius-control); background: var(--fsus-page); min-inline-size: 0; }
.attachment-card__head { display: flex; flex-wrap: wrap; align-items: center; justify-content: space-between; gap: var(--fsus-space-2); min-inline-size: 0; }
.attachment-card__name { font-size: var(--fsus-typography-body-md-size); font-weight: 500; color: var(--fsus-color-text-primary); overflow-wrap: anywhere; }
.attachment-card__badge { padding: 1px var(--fsus-space-2); border: 1px solid var(--fsus-color-border-subtle); border-radius: var(--fsus-radius-pill); background: var(--fsus-paper); font-size: var(--fsus-typography-caption-sm-size); color: var(--fsus-color-action-primary); }
.attachment-card__buttons, .attachment-actions { display: flex; flex-wrap: wrap; align-items: center; gap: var(--fsus-space-1); min-inline-size: 0; overflow-wrap: anywhere; }
.attachment-card__checks { display: grid; gap: var(--fsus-space-1); padding-block-start: var(--fsus-space-1); border-block-start: 1px solid var(--fsus-color-border-lighter); }
.attachment-picker { display: grid; gap: var(--fsus-space-2); min-inline-size: 0; justify-items: start; }
.attachment-picker > :first-child { inline-size: 100%; }
.media-footer { display: flex; flex-wrap: wrap; align-items: center; gap: var(--fsus-space-2); }
.media-library-link { font-size: var(--fsus-typography-caption-md-size); color: var(--fsus-color-action-primary); text-decoration: none; }
.media-library-link:hover { text-decoration: underline; }
.attachment-preview { display: grid; justify-items: start; gap: var(--fsus-space-2); padding: var(--fsus-space-3); border: 1px solid var(--fsus-color-border-lighter); border-radius: var(--fsus-radius-control); background: var(--fsus-page); }
.attachment-preview img { max-inline-size: 100%; max-block-size: 40vh; border-radius: var(--fsus-radius-control-small); object-fit: contain; }
.publication-actions { display: grid; gap: var(--fsus-space-2); }
.publication-confirmation { display: grid; gap: var(--fsus-space-2); padding: var(--fsus-space-3); border: 1px solid var(--fsus-color-border-subtle); border-radius: var(--fsus-radius-control); background: var(--fsus-page); overflow-wrap: anywhere; }
.publication-confirmation h3 { margin: 0; font-size: var(--fsus-typography-body-md-size); font-weight: 600; color: var(--fsus-color-text-primary); }
.publication-confirmation ul { margin: 0; padding-inline-start: 1.15rem; font-size: var(--fsus-typography-caption-md-size); color: var(--fsus-color-text-primary); }
</style>
