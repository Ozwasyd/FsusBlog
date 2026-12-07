<script setup lang="ts">
import { t } from '../siteLocale'
import { computed, nextTick, onBeforeUnmount, onMounted, ref, shallowRef, useId, watch, type ComponentPublicInstance } from 'vue'
import { FsusButton, FsusDrawer } from '@ozwasyd/fsusui'
import {
  createInspectorFocus, focusInspectorOpener, type InspectorHost, type InspectorPresentation,
} from './inspectorFocus'

const props = withDefaults(defineProps<{
  title?: string
  triggerLabel?: string
  nestedModalActive?: boolean
  opened?: boolean
  paneTarget?: HTMLElement
}>(), {
  opened: undefined,
})
const title = computed(() => props.title ?? t('author.editorInspector.article.inspector'))
const triggerLabel = computed(() => props.triggerLabel ?? t('author.editorInspector.inspector'))
const emit = defineEmits<{ 'update:opened': [value: boolean] }>()

const compactQuery = '(max-width: 1023px)'
const host = ref<InspectorHost>('pane')
const expanded = ref(false)
const hasOpened = ref(false)
const drawerOpened = ref(false)
const inspectorId = useId()
const titleId = `${inspectorId}-title`
const launcherButton = ref<InstanceType<typeof FsusButton>>()
const launcherElement = () =>
  launcherButton.value?.ref instanceof HTMLButtonElement ? launcherButton.value.ref : null
const pane = ref<HTMLElement>()
const parking = ref<HTMLElement>()

function drawerPresentation(owner: InspectorPresentation, key: number) {
  const target = ref<HTMLElement>()
  return {
    key,
    target,
    mount(element: Element | ComponentPublicInstance | null) {
      target.value = element instanceof HTMLElement ? element : undefined
      if (target.value) void nextTick(() => {
        if (drawer.value?.key === key && expanded.value && target.value?.isConnected) drawerOpened.value = true
      })
    },
    events: {
      'update:open': (value: boolean) => { if (!value) close(owner) },
    },
  }
}

const drawer = shallowRef<ReturnType<typeof drawerPresentation>>()
const contentTarget = computed(() =>
  (host.value === 'drawer' ? drawer.value?.target.value : pane.value) ?? parking.value)

const focus = createInspectorFocus<HTMLElement>({
  externalLauncher: launcherElement,
  restore: element => focusInspectorOpener(element, contentTarget.value ?? null),
  afterRender(restore) {
    let cancelled = false
    let frame: number | undefined
    void nextTick(() => {
      if (!cancelled) frame = window.requestAnimationFrame(restore)
    })
    return () => {
      cancelled = true
      if (frame !== undefined) window.cancelAnimationFrame(frame)
    }
  },
})

let current: InspectorPresentation | null = null
let drawerKey = 0
let media: MediaQueryList | undefined

function renderHost() {
  drawerOpened.value = false
  drawer.value = host.value === 'drawer' && current
    ? drawerPresentation(current, ++drawerKey)
    : undefined
}

function open(requested = false) {
  if (expanded.value) return
  hasOpened.value = true
  current = focus.open(host.value, requested ? launcherElement() : null)
  expanded.value = true
  renderHost()
  if (requested) emit('update:opened', true)
}

function close(owner: InspectorPresentation | null, requested = true) {
  if (!owner?.close()) return
  expanded.value = false
  // FsusDrawer closes in its render update; focus restoration follows its public model change.
  void nextTick(() => owner.closed())
  if (requested) emit('update:opened', false)
}

function rehost() {
  // Keep the current host stable while its comparison owns the modal surface.
  if (props.nestedModalActive) return
  const next = media?.matches ? 'drawer' : 'pane'
  if (next === host.value) return
  host.value = next
  current = focus.rehost(next)
  renderHost()
}

function onEscape(event: KeyboardEvent) {
  if (event.key !== 'Escape' || event.defaultPrevented || event.isComposing
      || !expanded.value || props.nestedModalActive) return
  const path = event.composedPath()
  if (host.value === 'drawer') {
    const panel = drawer.value?.target.value?.closest('[role="dialog"]')
    if (!panel) return
    if (!path.includes(panel)) {
      // Removing a focused control can leave focus on the page while the drawer is still open.
      if (event.target !== document.body && event.target !== document.documentElement) return
      if ([...document.querySelectorAll('[aria-modal="true"], dialog:modal')].some(
        modal => modal !== panel && modal.getClientRects().length > 0,
      )) return
    }
  } else if (path.some(node => node instanceof Element && node.matches('[aria-modal="true"]'))) return
  event.preventDefault()
  close(current)
}

watch(() => props.nestedModalActive, active => {
  if (!active) rehost()
})
watch(() => props.opened, opened => {
  if (opened === true) open()
  if (opened === false && expanded.value) close(current, false)
})

onMounted(() => {
  media = window.matchMedia(compactQuery)
  rehost()
  if (props.opened) open()
  media.addEventListener('change', rehost)
  window.addEventListener('keydown', onEscape)
})
onBeforeUnmount(() => {
  focus.dispose()
  current = null
  media?.removeEventListener('change', rehost)
  window.removeEventListener('keydown', onEscape)
})
</script>

<template>
  <FsusButton :key="host" ref="launcherButton" v-show="host === 'pane' || !expanded" class="inspector-launcher"
    :size="paneTarget ? 'sm' : undefined" :variant="paneTarget ? (expanded ? 'secondary' : 'ghost') : 'default'" native-type="button"
    v-bind="{ 'aria-expanded': expanded, 'aria-controls': host === 'pane' || drawer?.target.value ? inspectorId : undefined, 'aria-haspopup': host === 'drawer' ? 'dialog' : undefined }"
    @click="expanded ? close(current) : open(true)">{{ triggerLabel }}</FsusButton>
  <Teleport v-if="host === 'pane'" :to="paneTarget ?? 'body'" :disabled="!paneTarget">
    <Transition name="inspector-dock">
      <div v-show="expanded" class="inspector-dock-shell" :class="{ 'inspector-dock-shell--docked': Boolean(paneTarget) }">
        <aside :id="inspectorId" class="inspector-pane" :class="{ 'inspector-pane--docked': Boolean(paneTarget) }" :aria-labelledby="titleId">
          <header class="inspector-heading">
            <h2 :id="titleId">{{ title }}</h2>
            <FsusButton native-type="button" variant="ghost" size="sm" @click="close(current)">{{ t('comment.close') }}</FsusButton>
          </header>
          <div ref="pane" class="inspector-pane-content" />
        </aside>
      </div>
    </Transition>
  </Teleport>
  <FsusDrawer v-else-if="drawer" :key="drawer.key" :open="expanded" :title="title" placement="right" size="100%"
    :close-on-escape="false" v-on="drawer.events">
    <div :id="inspectorId" :ref="drawer.mount" class="inspector-drawer-content" />
  </FsusDrawer>
  <div ref="parking" hidden />
  <!-- Defer mounting the inspector slot tree until the inspector is opened once; then preserve state across toggles/rehosts. -->
  <Teleport v-if="hasOpened && contentTarget" :to="contentTarget">
    <div class="inspector-content"><slot :ready="expanded && (host === 'pane' || drawerOpened)" /></div>
  </Teleport>
</template>

<style scoped>
.inspector-launcher { grid-area: launcher; justify-self: start; }
.inspector-dock-shell { grid-area: pane; min-inline-size: 0; }
.inspector-dock-shell--docked { --dock-width: clamp(20.5rem, 26vw, 24.5rem); grid-area: auto; display: flex; justify-content: flex-start; flex: 0 0 auto; inline-size: var(--dock-width); block-size: 100%; overflow: hidden; }
.inspector-dock-enter-active, .inspector-dock-leave-active { transition: opacity var(--fsus-motion-control, 220ms) var(--fsus-motion-standard, cubic-bezier(0.4, 0, 0.2, 1)); }
.inspector-dock-leave-active { pointer-events: none; }
.inspector-dock-shell--docked.inspector-dock-enter-active, .inspector-dock-shell--docked.inspector-dock-leave-active { transition: inline-size var(--fsus-motion-panel, 300ms) var(--fsus-motion-emphasized, cubic-bezier(0.2, 0, 0, 1)), opacity var(--fsus-motion-control, 220ms) var(--fsus-motion-standard, cubic-bezier(0.4, 0, 0.2, 1)); }
.inspector-dock-enter-from, .inspector-dock-leave-to { opacity: 0; }
.inspector-dock-shell--docked.inspector-dock-enter-from, .inspector-dock-shell--docked.inspector-dock-leave-to { inline-size: 0; opacity: 0; }
@media (prefers-reduced-motion: reduce) {
  .inspector-dock-shell--docked.inspector-dock-enter-active, .inspector-dock-shell--docked.inspector-dock-leave-active { transition: opacity 120ms ease; }
  .inspector-dock-shell--docked.inspector-dock-enter-from, .inspector-dock-shell--docked.inspector-dock-leave-to { inline-size: var(--dock-width); }
}
:global(:root[data-fsus-motion='reduced']) .inspector-dock-shell--docked.inspector-dock-enter-active,
:global(:root[data-fsus-motion='reduced']) .inspector-dock-shell--docked.inspector-dock-leave-active { transition: opacity 120ms ease; }
:global(:root[data-fsus-motion='reduced']) .inspector-dock-shell--docked.inspector-dock-enter-from,
:global(:root[data-fsus-motion='reduced']) .inspector-dock-shell--docked.inspector-dock-leave-to { inline-size: var(--dock-width); }
:global(:root[data-fsus-motion='disabled']) .inspector-dock-enter-active,
:global(:root[data-fsus-motion='disabled']) .inspector-dock-leave-active,
:global(:root[data-fsus-motion='disabled']) .inspector-dock-shell--docked.inspector-dock-enter-active,
:global(:root[data-fsus-motion='disabled']) .inspector-dock-shell--docked.inspector-dock-leave-active { transition-duration: 1ms; }
.inspector-pane { position: sticky; inset-block-start: var(--fsus-space-4); align-self: start; display: grid; min-inline-size: 0; max-block-size: calc(100dvh - 2 * var(--fsus-space-4)); grid-template-rows: auto minmax(0, 1fr); border: 1px solid var(--fsus-color-border-subtle); border-radius: var(--fsus-radius-panel); background: var(--fsus-color-surface-base); overflow: hidden; }
.inspector-pane--docked { position: static; inset-block-start: auto; align-self: stretch; flex: 0 0 auto; inline-size: var(--dock-width); block-size: 100%; max-block-size: none; border: 0; border-inline-start: 1px solid var(--fsus-color-border-subtle); border-radius: 0; }
.inspector-heading { display: flex; align-items: center; justify-content: space-between; gap: var(--fsus-space-2); min-block-size: 3rem; border-block-end: 1px solid var(--fsus-color-border-subtle); padding: var(--fsus-space-2) var(--fsus-space-4); }
.inspector-heading h2 { margin: 0; font-size: var(--fsus-typography-body-lg-size); font-weight: 600; line-height: 1.35; color: var(--fsus-color-text-primary); }
.inspector-pane-content { min-block-size: 0; overflow: auto; overscroll-behavior: contain; scrollbar-gutter: stable; padding: var(--fsus-space-3) var(--fsus-space-4) var(--fsus-space-5); }
.inspector-drawer-content { padding-block-end: var(--fsus-space-4); }
.inspector-content { display: grid; grid-template-columns: minmax(0, 1fr); min-inline-size: 0; }
.inspector-content > :deep(:first-child) { padding-block-start: 0; }
.inspector-content :deep(label), .inspector-pane-content .inspector-content :deep(label) { font-size: var(--fsus-typography-caption-md-size); font-weight: 500; color: var(--fsus-color-text-muted); }
.inspector-content :deep(details) { min-inline-size: 0; padding-block: var(--fsus-space-2); border-block-end: 1px solid var(--fsus-color-border-light); }
.inspector-content > :deep(details:last-child) { border-block-end: 0; }
.inspector-content :deep(details > summary) { list-style: none; display: flex; align-items: center; gap: var(--fsus-space-2); min-block-size: 2.125rem; margin-inline: calc(-1 * var(--fsus-space-2)); padding: var(--fsus-space-1) var(--fsus-space-2); font-size: var(--fsus-typography-body-md-size); font-weight: 600; line-height: 1.4; color: var(--fsus-color-text-primary); cursor: pointer; user-select: none; border-radius: var(--fsus-radius-control); transition: color var(--fsus-motion-control-fast) var(--fsus-motion-standard), background-color var(--fsus-motion-control-fast) var(--fsus-motion-standard); }
.inspector-content :deep(details > summary::-webkit-details-marker) { display: none; }
.inspector-content :deep(details > summary::before) { content: ''; inline-size: 1em; block-size: 1em; flex-shrink: 0; background-color: currentColor; opacity: 0.68; mask: url("data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 16 16' fill='none' stroke='black' stroke-width='1.75' stroke-linecap='round' stroke-linejoin='round'%3E%3Cpath d='M4 6l4 4 4-4'/%3E%3C/svg%3E") no-repeat center / contain; -webkit-mask: url("data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 16 16' fill='none' stroke='black' stroke-width='1.75' stroke-linecap='round' stroke-linejoin='round'%3E%3Cpath d='M4 6l4 4 4-4'/%3E%3C/svg%3E") no-repeat center / contain; rotate: -90deg; }
.inspector-content :deep(details > summary:dir(rtl)::before) { rotate: 90deg; }
.inspector-content :deep(details[open] > summary::before) { rotate: 0deg; opacity: 0.9; }
.inspector-content :deep(details > summary:hover) { color: var(--fsus-color-action-primary); background: var(--fsus-color-fill-light); }
.inspector-content :deep(details > summary:focus-visible) { outline: 2px solid var(--fsus-color-action-primary); outline-offset: 2px; }
.inspector-content :deep(details::details-content) { interpolate-size: allow-keywords; overflow: clip; contain: layout; }
.inspector-content :deep(details:not([open])::details-content) { block-size: 0; }
.inspector-content :deep(details[open]) { padding-block-end: var(--fsus-space-4); }
@media (prefers-reduced-motion: no-preference) {
  .inspector-content :deep(details > summary::before) { transition: rotate 0.2s ease, opacity 0.2s ease; }
  .inspector-content :deep(details::details-content) { transition: block-size, content-visibility, display; transition-duration: var(--fsus-motion-control, 220ms); transition-timing-function: var(--fsus-motion-standard, ease); transition-behavior: allow-discrete; }
}
</style>
