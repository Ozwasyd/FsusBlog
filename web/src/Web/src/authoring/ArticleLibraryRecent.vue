<script setup lang="ts">
import { t, siteLocale } from '../siteLocale'
import { ref, shallowRef, watch } from 'vue'
import { FsusButton } from '@ozwasyd/fsusui'
import { listRecentOpens, type RecentOpenCursor, type RecentOpens } from '../../../Contracts/author-recent-opens'
import { ApiError } from '../../../Contracts/client'
import { currentAuthorSession as currentSession, identityEpoch } from '../session'
import { getMediumShortDateTimeFormatter } from '../dateFormatCache'
import { moveLibraryFocus } from './articleLibraryKeyboard'

const props = defineProps<{ active: boolean; version: number; articleId?: number; disabled: boolean }>()
const emit = defineEmits<{ open: [id: number, separate: boolean]; supported: [value: boolean] }>()
const page = shallowRef<RecentOpens>()
const cursors = shallowRef<readonly (RecentOpenCursor | undefined)[]>([undefined])
const loading = ref(false)
const failed = ref(false)
const retry = ref(0)
const results = ref<HTMLElement>()
const format = { format: (value: number | Date) => getMediumShortDateTimeFormatter(siteLocale.value).format(value) }
let availability: boolean | undefined

watch([identityEpoch, () => currentSession.value?.siteSessionId, () => currentSession.value?.canAuthor], () => {
  availability = undefined
  page.value = undefined
  emit('supported', false)
}, { flush: 'sync' })

const reloadSources = [() => props.active, () => props.version, identityEpoch, () => currentSession.value?.siteSessionId,
  () => currentSession.value?.canAuthor, retry] as const
watch(reloadSources, () => { cursors.value = [undefined] }, { flush: 'sync' })
watch([cursors, ...reloadSources], async ([trail, active, , epoch, handle], _, cleanup) => {
  // Opening the ordinary library probes only once for whether this site has recent history.
  if (!active && availability !== undefined) return
  page.value = undefined
  loading.value = false
  failed.value = false
  const session = currentSession.value
  if (!handle || !session?.canAuthor || session.expiresAt <= Date.now()) return
  const controller = new AbortController()
  cleanup(() => controller.abort())
  const valid = () => {
    const current = currentSession.value
    return !controller.signal.aborted && epoch === identityEpoch.value && current?.siteSessionId === handle &&
      current.canAuthor && current.expiresAt > Date.now()
  }
  loading.value = true
  try {
    const value = await listRecentOpens(handle, AbortSignal.any([controller.signal, AbortSignal.timeout(3_000)]), trail.at(-1))
    if (!valid()) return
    availability = true
    emit('supported', true)
    page.value = value
  } catch (error) {
    if (!valid()) return
    if (error instanceof ApiError && error.status === 404) {
      availability = false
      emit('supported', false)
      return
    }
    failed.value = true
  } finally {
    if (valid()) loading.value = false
  }
}, { immediate: true })

function movePage(forward: boolean) {
  const value = page.value
  if (!value || loading.value || (forward ? !value.next : cursors.value.length === 1)) return
  cursors.value = forward ? [...cursors.value, { token: value.next, revision: value.revision }] : cursors.value.slice(0, -1)
}

function keyEvent(event: KeyboardEvent, id: number) {
  if (event.key !== 'Enter' || !(event.ctrlKey || event.metaKey) || props.disabled) return
  event.preventDefault()
  emit('open', id, true)
}
</script>

<template>
  <section v-if="active" class="recent-panel" :aria-label="t('author.articleLibraryRecent.recent.article.opens')">
    <p v-if="loading" class="recent-status" role="status">{{ t('author.articleLibraryRecent.loading.recent.opens') }}</p>
    <p v-else-if="failed" class="recent-error" role="alert">{{ t('author.articleLibraryRecent.could.not.load.recent.opens') }}</p>
    <div v-if="failed" class="recent-retry">
      <FsusButton variant="ghost" size="sm" native-type="button" @click="retry++">{{ t('author.articleLibraryRecent.retry.recent.opens') }}</FsusButton>
    </div>
    <p v-if="page?.items.length === 0" class="recent-status" role="status">{{ t('author.articleLibraryRecent.no.recent.opens') }}</p>
    <ul v-if="page?.items.length" ref="results" class="recent-results" @keydown="moveLibraryFocus($event, results)">
      <li v-for="item in page.items" :key="item.articleId">
        <button type="button" :disabled="disabled" :aria-current="item.articleId === articleId ? 'true' : undefined"
          @click="emit('open', item.articleId, false)" @keydown="keyEvent($event, item.articleId)">
          <span>{{ item.title }}</span>
          <time :datetime="new Date(item.openedAt).toISOString()">{{ format.format(item.openedAt) }}</time>
        </button>
      </li>
    </ul>
    <div v-if="cursors.length > 1 || page?.next" class="recent-pages">
      <FsusButton variant="ghost" size="sm" native-type="button" :disabled="loading || !page || cursors.length === 1" @click="movePage(false)">{{ t('author.articleLibraryRecent.previous.recent.opens') }}</FsusButton>
      <FsusButton variant="ghost" size="sm" native-type="button" :disabled="loading || !page?.next" @click="movePage(true)">{{ t('author.articleLibraryRecent.next.recent.opens') }}</FsusButton>
    </div>
  </section>
</template>

<style scoped>
.recent-panel { display: grid; gap: var(--fsus-space-2); opacity: 1; }
@media (prefers-reduced-motion: no-preference) {
  .recent-panel { transition: opacity var(--fsus-motion-control-fast, 140ms) var(--fsus-motion-standard, ease); }
  @starting-style { .recent-panel { opacity: 0; } }
}
.recent-status, .recent-error { margin: 0; font-size: var(--fsus-typography-caption-md-size); line-height: 1.5; color: var(--fsus-color-text-muted); }
.recent-error { color: var(--fsus-color-status-danger); }
.recent-results { display: grid; gap: 2px; list-style: none; margin: 0; padding: 0; }
.recent-results button { display: grid; gap: 2px; inline-size: 100%; padding: var(--fsus-space-2); border: 1px solid transparent; border-radius: var(--fsus-radius-control); background: transparent; color: var(--fsus-color-text-primary); text-align: start; font: inherit; font-size: var(--fsus-typography-body-md-size); line-height: 1.4; overflow-wrap: anywhere; cursor: pointer; transition: background-color var(--fsus-motion-control-fast) var(--fsus-motion-standard), border-color var(--fsus-motion-control-fast) var(--fsus-motion-standard); }
.recent-results button:hover:not(:disabled) { background: var(--fsus-color-fill-light); }
.recent-results button[aria-current="true"] { border-color: var(--fsus-color-action-primary); background: var(--fsus-state-selected-bg); }
.recent-results button:focus-visible { outline: 2px solid var(--fsus-color-action-primary); outline-offset: -2px; }
.recent-results span { font-weight: 500; overflow-wrap: anywhere; }
.recent-results time { font-size: var(--fsus-typography-caption-sm-size); color: var(--fsus-color-text-muted); font-variant-numeric: tabular-nums; }
.recent-pages { display: flex; flex-wrap: wrap; justify-content: space-between; gap: var(--fsus-space-2); padding-block-start: var(--fsus-space-2); border-block-start: 1px solid var(--fsus-color-border-lighter); }
</style>
