<script setup lang="ts">
import { nextTick, watch } from 'vue'
import { FsusButton, FsusDrawer } from '@ozwasyd/fsusui'
import { t } from '../siteLocale'
const props = defineProps<{
  surface?: { key: number; compact: boolean; events: { close: () => void; closed: () => void; opened: () => void } }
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
  <Teleport v-if="surface && !surface.compact" :to="dockTarget ?? 'body'" :disabled="!dockTarget">
    <aside v-show="foreground" :key="surface.key" class="outline-pane" :class="{ 'outline-pane--docked': Boolean(dockTarget) }"
      :aria-labelledby="headingId" @keydown="emit('keydown', $event)">
      <header class="outline-header">
        <h2 :id="headingId">{{ panelName }}</h2>
        <FsusButton variant="ghost" size="sm" native-type="button" @click="emit('dismiss')">{{ t('comment.close') }}</FsusButton>
      </header>
      <slot />
    </aside>
  </Teleport>
  <FsusDrawer v-if="surface && surface.compact" :key="surface.key" :open="expanded" :title="panelName"
    placement="left" size="min(86vw, 22rem)" @update:open="value => { if (!value) surface?.events.close() }"><slot /></FsusDrawer>
</template>

<style scoped>
.outline-pane { position: fixed; z-index: 30; inset-block: calc(6rem + var(--fsus-space-4)) auto; inset-inline-start: var(--fsus-space-4); display: grid; max-block-size: calc(100dvh - 6rem - 2 * var(--fsus-space-4)); inline-size: min(20rem, 30vw); grid-template-rows: auto minmax(0, 1fr); border: 1px solid var(--fsus-color-border-subtle); border-radius: var(--fsus-radius-panel); background: var(--fsus-color-surface-base); box-shadow: var(--fsus-shadow-panel); }
.outline-pane--docked { position: static; z-index: auto; inset: auto; inline-size: 17rem; block-size: 100%; max-block-size: none; border: 0; border-inline-end: 1px solid var(--fsus-color-border-subtle); border-radius: 0; box-shadow: none; }
.outline-header { display: flex; align-items: center; justify-content: space-between; gap: var(--fsus-space-2); padding: var(--fsus-space-3) var(--fsus-space-4); border-block-end: 1px solid var(--fsus-color-border-subtle); }
.outline-header h2 { margin: 0; font-size: var(--fsus-typography-heading-sm-size); font-weight: 600; }
</style>
