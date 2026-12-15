<script setup lang="ts">
import { t } from '../siteLocale'
import { nextTick, onBeforeUnmount, ref, shallowRef, watch } from 'vue'
import { RouterLink } from 'vue-router'
import { FsusButton, FsusLink } from '@ozwasyd/fsusui'
import { ApiError } from '../../contracts/client'
import { savedViewPlacement, type SavedViewPlacement } from '../../contracts/saved-views'
import { WireLimits } from '../../contracts/wire-constants.generated'
import { credentialEpoch, currentAuthorSession as currentSession } from '../session'
import { savedViewRoute } from './savedViewLink'

defineProps<{ active: boolean; disabled: boolean }>()
const emit = defineEmits<{ available: [value: boolean] }>()
const placement = shallowRef<SavedViewPlacement>()
const offset = ref(0)
const loading = ref(false)
const failure = ref('')
const navigation = ref<HTMLElement>()
let request: AbortController | undefined

async function load(page?: { offset: number; revision: bigint }) {
  request?.abort()
  placement.value = undefined
  loading.value = false
  failure.value = ''
  offset.value = 0
  const session = currentSession.value
  const handle = session?.siteSessionId
  if (!handle || !session?.canAuthor || session.expiresAt <= Date.now()) return

  const epoch = credentialEpoch.value
  const controller = request = new AbortController()
  const signal = AbortSignal.any([controller.signal, AbortSignal.timeout(3_000)])
  const current = () => {
    const observed = currentSession.value
    return !controller.signal.aborted && credentialEpoch.value === epoch && observed?.canAuthor === true &&
      observed.siteSessionId === handle && observed.expiresAt > Date.now()
  }
  loading.value = true
  try {
    const result = await savedViewPlacement(handle, page, signal)
    if (!current() || signal.aborted) return
    placement.value = result
    offset.value = page?.offset ?? 0
    if (!page) emit('available', result.pins.length > 0)
  } catch (error) {
    if (!current()) return
    if (error instanceof ApiError && [401, 403, 404].includes(error.status)) {
      emit('available', false)
      return
    }
    failure.value = error instanceof ApiError && error.status === 409
      ? t('author.articleLibrarySaved.pinned.views.changed.reload.them.from.the.first.page') : t('author.articleLibrarySaved.could.not.load.pinned.views')
  } finally {
    if (current()) loading.value = false
  }
}

async function movePage(direction: -1 | 1) {
  const current = placement.value
  if (!current || loading.value) return
  const page = direction === 1 ? current.offset : offset.value - WireLimits.SavedViewPageSize
  if (page < 0 || direction === 1 && page === 0) return
  const started = load(page === 0 ? undefined : { offset: page, revision: current.revision })
  const pending = request
  await started
  await nextTick()
  if (request === pending && !pending?.signal.aborted)
    navigation.value?.querySelector<HTMLElement>('a[href], button:not([disabled])')?.focus()
}

watch(credentialEpoch, () => {
  emit('available', false)
  void load()
}, { immediate: true, flush: 'sync' })
onBeforeUnmount(() => request?.abort())
</script>

<template>
  <nav v-if="active" ref="navigation" :aria-label="t('author.articleLibrarySaved.pinned.saved.views')" class="pinned-views">
    <p v-if="loading" class="pinned-status" role="status">{{ t('author.articleLibrarySaved.loading.pinned.views') }}</p>
    <p v-else-if="failure" class="pinned-error" role="alert">{{ failure }}</p>
    <div v-if="failure">
      <FsusButton variant="ghost" size="sm" native-type="button" @click="load()">{{ t('author.articleLibrarySaved.reload.pinned.views') }}</FsusButton>
    </div>
    <p v-if="placement?.pins.length === 0" class="pinned-status" role="status">{{ t('author.articleLibrarySaved.no.pinned.views.on.this.page') }}</p>
    <ul v-if="placement?.pins.length">
      <li v-for="view in placement.pins" :key="view.id">
        <RouterLink :to="{ name: savedViewRoute, query: { view: view.id, viewSchema: '1' } }" custom v-slot="{ href, navigate }">
          <FsusLink class="pinned-view-link" :href="href" :disabled="disabled" @click="navigate">{{ view.name }}</FsusLink>
        </RouterLink>
      </li>
    </ul>
    <div v-if="offset || placement?.offset" class="pinned-pages">
      <FsusButton variant="ghost" size="sm" native-type="button" :disabled="!offset" @click="movePage(-1)">{{ t('author.articleLibrarySaved.previous.pinned.views') }}</FsusButton>
      <FsusButton variant="ghost" size="sm" native-type="button" :disabled="!placement?.offset" @click="movePage(1)">{{ t('author.articleLibrarySaved.next.pinned.views') }}</FsusButton>
    </div>
  </nav>
</template>

<style scoped>
.pinned-views { display: grid; gap: var(--fsus-space-2); opacity: 1; }
@media (prefers-reduced-motion: no-preference) {
  .pinned-views { transition: opacity var(--fsus-motion-control-fast, 140ms) var(--fsus-motion-standard, ease); }
  @starting-style { .pinned-views { opacity: 0; } }
}
.pinned-status, .pinned-error { margin: 0; font-size: var(--fsus-typography-caption-md-size); line-height: 1.5; color: var(--fsus-color-text-muted); }
.pinned-error { color: var(--fsus-color-status-danger); }
.pinned-views ul { display: grid; gap: 2px; list-style: none; padding: 0; margin: 0; }
.pinned-views li { overflow-wrap: anywhere; }
.pinned-views .pinned-view-link { box-sizing: border-box; display: flex; align-items: center; inline-size: 100%; min-block-size: 2.25rem; padding: var(--fsus-space-1) var(--fsus-space-2); border-radius: var(--fsus-radius-control); font-size: var(--fsus-typography-body-md-size); font-weight: 500; text-align: start; transition: background-color var(--fsus-motion-control-fast) var(--fsus-motion-standard); }
.pinned-views .pinned-view-link:hover { background: var(--fsus-color-fill-light); }
.pinned-pages { display: flex; flex-wrap: wrap; justify-content: space-between; gap: var(--fsus-space-2); padding-block-start: var(--fsus-space-2); border-block-start: 1px solid var(--fsus-color-border-lighter); }
</style>
