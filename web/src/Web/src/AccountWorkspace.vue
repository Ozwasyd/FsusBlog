<script setup lang="ts">
import { ref, watch, type HTMLAttributes } from 'vue'
import { RouterLink, useRoute } from 'vue-router'
import { FsusButton, FsusDrawer } from '@ozwasyd/fsusui'
import type { ThemeMode } from '@ozwasyd/fsusui/theme'
import SiteHeaderPreferences from './SiteHeaderPreferences.vue'
import { siteTitle } from './siteBrand'

defineProps<{ home: string; label: string; links: readonly { to: string; label: string }[]; themeMode?: ThemeMode; surface?: 'account' | 'task' }>()
const emit = defineEmits<{ theme: [mode: ThemeMode] }>()
const route = useRoute()
const open = ref(false)
watch(() => route.fullPath, () => { open.value = false })
</script>

<template>
  <div class="account-workspace" :class="{ 'is-task-surface': surface === 'task' }">
    <header class="account-workspace-header" aria-label="Site header">
      <div class="account-workspace-bar">
        <RouterLink class="workspace-brand" :to="home">{{ siteTitle }}</RouterLink>
        <div class="account-workspace-actions">
          <div class="account-workspace-header-actions">
            <SiteHeaderPreferences :theme-mode="themeMode" @theme="emit('theme', $event)" />
            <slot name="actions" :drawer="false" />
          </div>
          <FsusButton class="account-workspace-menu" :ariaLabel="label"
            v-bind="{ 'aria-haspopup': 'dialog', 'aria-expanded': open }" @click="open = true">
            {{ label }}
          </FsusButton>
        </div>
      </div>
    </header>
    <div class="account-workspace-frame" :class="{ 'is-single-column': !links.length }">
      <nav v-if="links.length" class="account-workspace-nav" :aria-label="label">
        <RouterLink v-for="link in links" :key="link.to" :to="link.to">{{ link.label }}</RouterLink>
      </nav>
      <div class="account-workspace-content" v-bind="({ 'data-fsus-density': surface === 'task' ? 'compact' : undefined }) as HTMLAttributes" tabindex="-1"><slot /></div>
    </div>
    <FsusDrawer v-model:open="open" :title="label" placement="right" size="clamp(min(18.5rem, calc(100vw - 24px)), 80vw, 20rem)">
      <div class="account-workspace-drawer">
        <nav v-if="links.length" class="account-workspace-drawer-nav" :aria-label="label">
          <RouterLink v-for="link in links" :key="link.to" :to="link.to" @click="open = false">{{ link.label }}</RouterLink>
        </nav>
        <div class="account-workspace-drawer-section">
          <SiteHeaderPreferences mobile :theme-mode="themeMode" @theme="emit('theme', $event)" />
        </div>
        <div v-if="$slots.actions" class="account-workspace-drawer-section account-workspace-drawer-actions" @click="open = false">
          <slot name="actions" :drawer="true" />
        </div>
      </div>
    </FsusDrawer>
  </div>
</template>

<style scoped>
.account-workspace-header { position: sticky; inset-block-start: 0; z-index: 50; border-block-end: 1px solid var(--fsus-color-border-lighter); background: var(--fsus-paper); }
.account-workspace-bar { display: flex; align-items: center; justify-content: space-between; gap: var(--fsus-space-3); inline-size: min(76rem, 100%); min-block-size: 92px; margin-inline: auto; padding-inline: 24px; }
.workspace-brand { display: inline-flex; align-items: center; min-inline-size: 0; min-block-size: 44px; overflow: hidden; color: var(--fsus-color-text-primary); text-overflow: ellipsis; white-space: nowrap; }
.account-workspace-actions { flex: 0 0 auto; display: flex; align-items: center; gap: var(--fsus-space-2); }
.account-workspace-header-actions { display: flex; align-items: center; gap: var(--fsus-space-3); }
.account-workspace-menu { display: none; min-block-size: 44px; }
.account-workspace-frame { display: grid; grid-template-columns: 10.5rem minmax(0, 1fr); gap: clamp(1.25rem, 3vw, 2.5rem); inline-size: min(76rem, 100%); margin-inline: auto; padding-inline: 24px; }
.account-workspace-frame.is-single-column { grid-template-columns: minmax(0, 1fr); }
.account-workspace-nav, .account-workspace-drawer-nav { display: grid; align-content: start; gap: .25rem; }
.account-workspace-drawer { display: grid; align-content: start; gap: 1rem; }
.account-workspace-drawer-section { padding-block-start: 1rem; border-block-start: 1px solid var(--fsus-color-border-lighter); }
.account-workspace-drawer-section:first-child { padding-block-start: 0; border-block-start: 0; }
.account-workspace-drawer-actions { display: grid; gap: .5rem; }
.account-workspace-drawer-actions :slotted(*) { inline-size: 100%; margin: 0; }
.account-workspace-nav { padding-block: clamp(2.75rem, 8vw, 5rem); }
.account-workspace.is-task-surface .account-workspace-nav { padding-block: var(--fsus-space-6); }
.account-workspace-content { min-inline-size: 0; }
.account-workspace.is-task-surface .account-workspace-content { padding-block: var(--fsus-space-6) var(--fsus-space-8); }
.account-workspace-nav a, .account-workspace-drawer-nav a { position: relative; display: flex; align-items: center; min-block-size: 40px; padding-inline: .75rem; border-radius: var(--fsus-radius-control); color: var(--fsus-color-text-muted); font-size: var(--fsus-typography-body-md-size); line-height: 1.4; text-decoration: none; transition: color var(--fsus-motion-control) var(--fsus-motion-standard), background-color var(--fsus-motion-control) var(--fsus-motion-standard); }
.account-workspace-nav a:hover, .account-workspace-drawer-nav a:hover, .account-workspace-nav [aria-current="page"], .account-workspace-drawer-nav [aria-current="page"] { color: var(--fsus-color-text-primary); background: var(--fsus-color-fill-light); }
.account-workspace-nav [aria-current="page"], .account-workspace-drawer-nav [aria-current="page"] { font-weight: 500; }
.account-workspace-nav [aria-current="page"]::before, .account-workspace-drawer-nav [aria-current="page"]::before { content: ""; position: absolute; inset-block: .5rem; inset-inline-start: 0; inline-size: 2px; border-radius: 999px; background: var(--fsus-scholarly-blue); }
@media (max-width: 767px), (pointer: coarse) {
  .account-workspace-nav a, .account-workspace-drawer-nav a { min-block-size: 44px; }
}
@media (max-width: 767px) {
  .account-workspace-bar { min-block-size: 84px; padding-inline: 16px; gap: .5rem; }
  .account-workspace-header-actions { display: none; }
  .account-workspace-menu { display: inline-flex; }
  .account-workspace-frame { display: block; padding-inline: 0; }
  .account-workspace-nav { display: none; }
  .account-workspace.is-task-surface .account-workspace-content { padding-inline: 16px; padding-block: var(--fsus-space-5) var(--fsus-space-6); }
}
</style>
