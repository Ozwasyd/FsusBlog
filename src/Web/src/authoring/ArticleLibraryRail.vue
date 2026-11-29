<script setup lang="ts">
import { t } from '../siteLocale'
import { computed, nextTick, onBeforeUnmount, onMounted, ref, useId, watch, type ComponentPublicInstance } from 'vue'
import { FsusButton, FsusDrawer } from '@ozwasyd/fsusui'
import ArticleLibraryResults from './ArticleLibraryResults.vue'
import ArticleLibraryRecent from './ArticleLibraryRecent.vue'
import ArticleLibrarySaved from './ArticleLibrarySaved.vue'
import { identityEpoch } from '../session'

const props = defineProps<{
  articleId?: number; articleRevision?: bigint; recentOpensVersion: number; disabled: boolean
  activate: (id: number) => Promise<boolean>; dockTarget?: HTMLElement; fallbackOpener?: () => HTMLElement | null
}>()
const emit = defineEmits<{ visibility: [open: boolean] }>()

const visible = ref(false)
const contentMounted = ref(false)
const recentAvailable = ref(false)
const pinnedAvailable = ref(false)
const mode = ref<'all' | 'recent' | 'pinned'>('all')
const compact = ref(false)
const launcherBtn = ref<ComponentPublicInstance & { ref?: HTMLButtonElement }>()
const results = ref<InstanceType<typeof ArticleLibraryResults>>()
const desktop = ref<HTMLElement>()
const drawer = ref<HTMLElement>()
const parking = ref<HTMLElement>()
const target = computed(() => (compact.value ? drawer.value : desktop.value) ?? parking.value)
const paneId = computed(() => visible.value && target.value !== parking.value ? sectionId : undefined)
const title = computed(() => t('author.articleLibraryRail.article.library'))
const sectionId = useId()
let media: MediaQueryList | undefined
let generation = 0
let shouldRefocus = true

function launcherElement(): HTMLElement | null {
  if (launcherBtn.value?.ref instanceof HTMLElement) return launcherBtn.value.ref
  if (launcherBtn.value?.$el instanceof HTMLElement) return launcherBtn.value.$el
  return null
}

function viewport() {
  const next = media?.matches ?? false
  if (next === compact.value) return
  compact.value = next
  const intent = ++generation
  if (visible.value && !next) void nextTick(() => { if (visible.value && generation === intent && mode.value === 'all') results.value?.focus() })
}

onMounted(() => {
  media = window.matchMedia('(max-width: 1023px)')
  viewport()
  media.addEventListener('change', viewport)
})
onBeforeUnmount(() => {
  media?.removeEventListener('change', viewport)
  ++generation
})
watch(identityEpoch, () => {
  ++generation
  visible.value = false
  contentMounted.value = false
}, { flush: 'sync' })
watch(visible, open => {
  if (open) contentMounted.value = true
  recentAvailable.value = false
  pinnedAvailable.value = false
  mode.value = 'all'
  emit('visibility', open)
}, { flush: 'sync' })

function onDockAfterLeave() {
  if (!visible.value) contentMounted.value = false
}
watch([visible, compact], ([open, narrow], _, cleanup) => {
  if (!open || !narrow) return
  const intent = generation
  let current = true
  cleanup(() => { current = false })
  void nextTick(() => {
    if (current && visible.value && compact.value && generation === intent && mode.value === 'all') results.value?.focus()
  })
}, { flush: 'post' })

function recentSupport(supported: boolean) {
  recentAvailable.value = supported
  if (!supported && mode.value === 'recent') mode.value = 'all'
}

function pinnedSupport(supported: boolean) {
  pinnedAvailable.value = supported
  if (!supported && mode.value === 'pinned') {
    mode.value = 'all'
    const intent = generation
    void nextTick(() => { if (visible.value && generation === intent && mode.value === 'all') results.value?.focus() })
  }
}

async function open() {
  if (visible.value) return
  const intent = ++generation
  visible.value = true
  if (!compact.value) {
    await nextTick()
    if (visible.value && generation === intent) results.value?.focus()
  }
}

async function toggle() {
  if (visible.value) return close()
  await open()
}

let closing = 0
function refocus(intent = closing) {
  if (!visible.value && generation === intent && shouldRefocus) {
    ;(launcherElement() ?? props.fallbackOpener?.())?.focus({ preventScroll: true })
  }
}

function close(restoreFocus = true) {
  if (!visible.value) return
  shouldRefocus = restoreFocus
  visible.value = false
  const intent = closing = ++generation
  if (restoreFocus) void nextTick(() => refocus(intent))
}

async function activate(id: number, separate: boolean) {
  if (props.disabled || !visible.value) return
  if (separate) {
    window.open(`/admin/articles/edit/${id}`, '_blank', 'noopener')
    return
  }
  const intent = ++generation
  if (await props.activate(id) && generation === intent && compact.value) close()
}

defineExpose({ open, close, toggle, visible })
</script>

<template>
  <div v-if="!compact" class="library-rail">
    <FsusButton ref="launcherBtn" class="library-launcher" size="sm" :variant="visible ? 'secondary' : 'ghost'"
      native-type="button" v-bind="{ 'aria-expanded': visible, 'aria-controls': paneId }" @click="toggle">{{ title }}</FsusButton>
  </div>
  <Teleport v-if="!compact" :to="dockTarget ?? 'body'" :disabled="!dockTarget">
    <Transition name="library-dock" @after-leave="onDockAfterLeave">
      <div v-show="visible" class="library-dock-shell" :class="{ 'library-dock-shell--docked': Boolean(dockTarget) }">
        <aside :id="sectionId" class="library-pane" :class="{ 'library-pane--docked': Boolean(dockTarget) }"
          :aria-label="title" @keydown.esc.stop.prevent="close()">
          <header class="library-pane__header">
            <h2>{{ title }}</h2>
            <FsusButton variant="ghost" size="sm" native-type="button" @click="close()">{{ t('author.articleLibraryRail.close.library') }}</FsusButton>
          </header>
          <div ref="desktop" class="library-pane__body" />
        </aside>
      </div>
    </Transition>
  </Teleport>
  <FsusDrawer v-if="compact" :open="visible" :title="title" placement="left" size="min(25rem, 100%)"
    @update:open="value => { if (!value) close() }">
    <div :id="sectionId" ref="drawer" class="library-drawer-body" />
  </FsusDrawer>
  <div ref="parking" hidden />
  <Teleport v-if="target" :to="target">
    <template v-if="compact ? visible : contentMounted">
      <div v-if="recentAvailable || pinnedAvailable" class="library-modes" role="group" :aria-label="t('author.articleLibraryRail.article.library.views')">
        <button type="button" :aria-pressed="mode === 'all'" @click="mode = 'all'">{{ t('author.articleLibraryRail.all.articles') }}</button>
        <button v-if="recentAvailable" type="button" :aria-pressed="mode === 'recent'" @click="mode = 'recent'">{{ t('author.articleLibraryRail.recent.opens') }}</button>
        <button v-if="pinnedAvailable" type="button" :aria-pressed="mode === 'pinned'" @click="mode = 'pinned'">{{ t('author.savedViewPanel.pinned.views') }}</button>
      </div>
      <div v-show="mode === 'all'" class="library-view-panel">
        <ArticleLibraryResults ref="results" :article-id="articleId" :article-revision="articleRevision" :disabled="disabled" @open="activate" />
      </div>
      <ArticleLibraryRecent :active="mode === 'recent'" :version="recentOpensVersion" :article-id="articleId" :disabled="disabled"
        @supported="recentSupport" @open="activate" />
      <ArticleLibrarySaved :active="mode === 'pinned'" :disabled="disabled" @available="pinnedSupport" />
    </template>
  </Teleport>
</template>

<style scoped>
.library-rail { display: inline-flex; align-items: center; }
.library-dock-shell { display: contents; }
.library-dock-shell--docked { --dock-width: 18.5rem; display: flex; justify-content: flex-end; flex: 0 0 auto; inline-size: var(--dock-width); block-size: 100%; overflow: hidden; }
.library-dock-enter-active, .library-dock-leave-active { transition: opacity var(--fsus-motion-control, 220ms) var(--fsus-motion-standard, cubic-bezier(0.4, 0, 0.2, 1)); }
.library-dock-leave-active { pointer-events: none; }
.library-dock-shell--docked.library-dock-enter-active, .library-dock-shell--docked.library-dock-leave-active { transition: inline-size var(--fsus-motion-panel, 300ms) var(--fsus-motion-emphasized, cubic-bezier(0.2, 0, 0, 1)), opacity var(--fsus-motion-control, 220ms) var(--fsus-motion-standard, cubic-bezier(0.4, 0, 0.2, 1)); }
.library-dock-enter-from, .library-dock-leave-to { opacity: 0; }
.library-dock-shell--docked.library-dock-enter-from, .library-dock-shell--docked.library-dock-leave-to { inline-size: 0; opacity: 0; }
@media (prefers-reduced-motion: reduce) {
  .library-dock-shell--docked.library-dock-enter-active, .library-dock-shell--docked.library-dock-leave-active { transition: opacity 120ms ease; }
  .library-dock-shell--docked.library-dock-enter-from, .library-dock-shell--docked.library-dock-leave-to { inline-size: var(--dock-width); }
}
:global(:root[data-fsus-motion='reduced']) .library-dock-shell--docked.library-dock-enter-active,
:global(:root[data-fsus-motion='reduced']) .library-dock-shell--docked.library-dock-leave-active { transition: opacity 120ms ease; }
:global(:root[data-fsus-motion='reduced']) .library-dock-shell--docked.library-dock-enter-from,
:global(:root[data-fsus-motion='reduced']) .library-dock-shell--docked.library-dock-leave-to { inline-size: var(--dock-width); }
:global(:root[data-fsus-motion='disabled']) .library-dock-enter-active,
:global(:root[data-fsus-motion='disabled']) .library-dock-leave-active,
:global(:root[data-fsus-motion='disabled']) .library-dock-shell--docked.library-dock-enter-active,
:global(:root[data-fsus-motion='disabled']) .library-dock-shell--docked.library-dock-leave-active { transition-duration: 1ms; }
.library-pane { position: absolute; z-index: 15; inset-block-start: calc(100% + var(--fsus-space-2)); inset-inline-start: 0; inline-size: min(23rem, calc(100vw - 4rem)); max-block-size: min(38rem, 62dvh); display: grid; grid-template-rows: auto minmax(0, 1fr); overflow: hidden; border: 1px solid var(--fsus-color-border-subtle); border-radius: var(--fsus-radius-panel); background: var(--fsus-color-surface-base); }
.library-pane--docked { position: static; z-index: auto; inset: auto; flex: 0 0 auto; inline-size: var(--dock-width); block-size: 100%; max-block-size: none; border: 0; border-inline-end: 1px solid var(--fsus-color-border-subtle); border-radius: 0; }
.library-pane__header { display: flex; align-items: center; justify-content: space-between; gap: var(--fsus-space-2); min-block-size: 3rem; padding: var(--fsus-space-2) var(--fsus-space-4); border-block-end: 1px solid var(--fsus-color-border-subtle); }
.library-pane__header h2 { font-size: var(--fsus-typography-body-lg-size); font-weight: 600; line-height: 1.35; color: var(--fsus-color-text-primary); margin: 0; }
.library-pane__body { min-block-size: 0; overflow: auto; overscroll-behavior: contain; scrollbar-gutter: stable; padding: var(--fsus-space-3) var(--fsus-space-4) var(--fsus-space-4); }
.library-drawer-body { display: grid; gap: var(--fsus-space-2); }
.library-modes { display: grid; grid-auto-flow: column; grid-auto-columns: minmax(0, 1fr); gap: 2px; margin-block: 0 var(--fsus-space-3); padding: 3px; border: 1px solid var(--fsus-color-border-subtle); border-radius: var(--fsus-radius-control); background: var(--fsus-page); }
.library-modes button { min-inline-size: 0; min-block-size: 1.875rem; padding-inline: var(--fsus-space-1); border: 0; border-radius: var(--fsus-radius-control-small); background: transparent; color: var(--fsus-color-text-muted); font: inherit; font-size: .78125rem; font-weight: 500; white-space: nowrap; overflow: hidden; text-overflow: ellipsis; cursor: pointer; transition: color var(--fsus-motion-control-fast) var(--fsus-motion-standard), background-color var(--fsus-motion-control-fast) var(--fsus-motion-standard); }
.library-modes button:hover { color: var(--fsus-color-text-primary); }
.library-modes button[aria-pressed='true'] { background: var(--fsus-color-surface-base); color: var(--fsus-color-text-primary); font-weight: 600; box-shadow: 0 1px 2px rgb(0 0 0 / 6%); }
.library-modes button:focus-visible { outline: 2px solid var(--fsus-color-action-primary); outline-offset: -2px; }
.library-view-panel { opacity: 1; }
@media (prefers-reduced-motion: no-preference) {
  .library-view-panel { transition: opacity var(--fsus-motion-control-fast, 140ms) var(--fsus-motion-standard, ease); }
  @starting-style { .library-view-panel { opacity: 0; } }
}
</style>
