<script setup lang="ts">
import { nextTick, watch } from 'vue'
import { FsusButton, FsusDrawer } from '@ozwasyd/fsusui'
import { t } from '../siteLocale'
const props = defineProps<{
  surface?: { key: number; compact: boolean; events: { close: () => void; closed: () => void; opened: () => void } }
  compact?: boolean
  dockTarget?: HTMLElement; foreground: boolean; expanded: boolean; headingId: string; panelName: string
}>()
const emit = defineEmits<{ keydown: [event: KeyboardEvent]; dismiss: [] }>()

watch([() => props.surface, () => props.expanded], ([owner, expanded], _, cleanup) => {
  if (!owner?.compact) return
  let current = true
  cleanup(() => { current = false })
  void nextTick(() => {
    if (!current || props.surface !== owner || props.expanded !== expanded) return
    if (expanded) owner.events.opened()
    else owner.events.closed()
  })
}, { immediate: true, flush: 'post' })
</script>

<template>
  <Teleport v-if="!compact" :to="dockTarget ?? 'body'" :disabled="!dockTarget">
    <Transition name="outline-dock">
      <div v-if="surface && !surface.compact" v-show="foreground" :key="surface.key"
        class="outline-dock-shell" :class="{ 'outline-dock-shell--docked': Boolean(dockTarget) }">
        <aside class="outline-pane" :class="{ 'outline-pane--docked': Boolean(dockTarget) }"
          :aria-labelledby="headingId" @keydown="emit('keydown', $event)">
          <header class="outline-header">
            <h2 :id="headingId">{{ panelName }}</h2>
            <FsusButton variant="ghost" size="sm" native-type="button" @click="emit('dismiss')">{{ t('comment.close') }}</FsusButton>
          </header>
          <slot />
        </aside>
      </div>
    </Transition>
  </Teleport>
  <FsusDrawer v-if="surface && surface.compact" :key="surface.key" :open="expanded" :title="panelName"
    placement="left" size="min(86vw, 22rem)" @update:open="value => { if (!value) surface?.events.close() }"><slot /></FsusDrawer>
</template>

<style scoped>
.outline-dock-shell { display: contents; }
.outline-dock-shell--docked { --dock-width: 17rem; display: flex; justify-content: flex-end; flex: 0 0 auto; inline-size: var(--dock-width); block-size: 100%; overflow: hidden; }
.outline-dock-enter-active, .outline-dock-leave-active { transition: opacity var(--fsus-motion-control, 220ms) var(--fsus-motion-standard, cubic-bezier(0.4, 0, 0.2, 1)); }
.outline-dock-leave-active { pointer-events: none; }
.outline-dock-shell--docked.outline-dock-enter-active, .outline-dock-shell--docked.outline-dock-leave-active { transition: inline-size var(--fsus-motion-panel, 300ms) var(--fsus-motion-emphasized, cubic-bezier(0.2, 0, 0, 1)), opacity var(--fsus-motion-control, 220ms) var(--fsus-motion-standard, cubic-bezier(0.4, 0, 0.2, 1)); }
.outline-dock-enter-from, .outline-dock-leave-to { opacity: 0; }
.outline-dock-shell--docked.outline-dock-enter-from, .outline-dock-shell--docked.outline-dock-leave-to { inline-size: 0; opacity: 0; }
@media (prefers-reduced-motion: reduce) {
  .outline-dock-shell--docked.outline-dock-enter-active, .outline-dock-shell--docked.outline-dock-leave-active { transition: opacity 120ms ease; }
  .outline-dock-shell--docked.outline-dock-enter-from, .outline-dock-shell--docked.outline-dock-leave-to { inline-size: var(--dock-width); }
}
:global(:root[data-fsus-motion='reduced']) .outline-dock-shell--docked.outline-dock-enter-active,
:global(:root[data-fsus-motion='reduced']) .outline-dock-shell--docked.outline-dock-leave-active { transition: opacity 120ms ease; }
:global(:root[data-fsus-motion='reduced']) .outline-dock-shell--docked.outline-dock-enter-from,
:global(:root[data-fsus-motion='reduced']) .outline-dock-shell--docked.outline-dock-leave-to { inline-size: var(--dock-width); }
:global(:root[data-fsus-motion='disabled']) .outline-dock-enter-active,
:global(:root[data-fsus-motion='disabled']) .outline-dock-leave-active,
:global(:root[data-fsus-motion='disabled']) .outline-dock-shell--docked.outline-dock-enter-active,
:global(:root[data-fsus-motion='disabled']) .outline-dock-shell--docked.outline-dock-leave-active { transition-duration: 1ms; }
.outline-pane { position: fixed; z-index: 30; inset-block: calc(6rem + var(--fsus-space-4)) auto; inset-inline-start: var(--fsus-space-4); display: grid; max-block-size: calc(100dvh - 6rem - 2 * var(--fsus-space-4)); inline-size: min(20rem, 30vw); grid-template-rows: auto minmax(0, 1fr); border: 1px solid var(--fsus-color-border-subtle); border-radius: var(--fsus-radius-panel); background: var(--fsus-color-surface-base); box-shadow: var(--fsus-shadow-panel); }
.outline-pane--docked { position: static; z-index: auto; inset: auto; flex: 0 0 auto; inline-size: var(--dock-width); block-size: 100%; max-block-size: none; border: 0; border-inline-end: 1px solid var(--fsus-color-border-subtle); border-radius: 0; box-shadow: none; }
.outline-header { display: flex; align-items: center; justify-content: space-between; gap: var(--fsus-space-2); min-block-size: 3rem; padding: var(--fsus-space-2) var(--fsus-space-4); border-block-end: 1px solid var(--fsus-color-border-subtle); }
.outline-header h2 { margin: 0; font-size: var(--fsus-typography-body-lg-size); font-weight: 600; line-height: 1.35; color: var(--fsus-color-text-primary); }
</style>
