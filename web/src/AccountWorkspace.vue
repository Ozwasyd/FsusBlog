<script setup lang="ts">
import { computed, ref, watch, type HTMLAttributes } from 'vue'
import { RouterLink, useRoute } from 'vue-router'
import { FsusButton, FsusDrawer } from '@ozwasyd/fsusui'
import type { ThemeMode } from '@ozwasyd/fsusui/theme'
import SiteHeaderPreferences from './SiteHeaderPreferences.vue'
import { siteTitle } from './siteBrand'

export type WorkspaceNavLink = Readonly<{ to: string; label: string }>
export type WorkspaceNavGroup = Readonly<{ key?: string; label: string; links: readonly WorkspaceNavLink[] }>

const props = defineProps<{
  home: string
  label: string
  links?: readonly WorkspaceNavLink[]
  groups?: readonly WorkspaceNavGroup[]
  themeMode?: ThemeMode
  surface?: 'account' | 'task'
}>()
const emit = defineEmits<{ theme: [mode: ThemeMode] }>()
const route = useRoute()
const open = ref(false)
watch(() => route.fullPath, () => { open.value = false })

const hasNav = computed(() =>
  Boolean((props.groups && props.groups.some(g => g.links.length > 0)) || (props.links && props.links.length > 0)),
)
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
    <div class="account-workspace-frame" :class="{ 'is-single-column': !hasNav }">
      <nav v-if="hasNav" class="account-workspace-nav" :aria-label="label">
        <template v-if="groups?.length">
          <div v-for="group in groups" :key="group.key ?? group.label" class="account-workspace-nav-group">
            <p class="account-workspace-nav-group-label">{{ group.label }}</p>
            <div class="account-workspace-nav-links">
              <RouterLink v-for="link in group.links" :key="link.to" :to="link.to">{{ link.label }}</RouterLink>
            </div>
          </div>
        </template>
        <div v-else-if="links?.length" class="account-workspace-nav-links">
          <RouterLink v-for="link in links" :key="link.to" :to="link.to">{{ link.label }}</RouterLink>
        </div>
      </nav>
      <div class="account-workspace-content" v-bind="({ 'data-fsus-density': surface === 'task' ? 'compact' : undefined }) as HTMLAttributes" tabindex="-1"><slot /></div>
    </div>
    <FsusDrawer v-model:open="open" :title="label" placement="right" size="clamp(min(18.5rem, calc(100vw - 24px)), 80vw, 20rem)">
      <div class="account-workspace-drawer">
        <nav v-if="hasNav" class="account-workspace-drawer-nav" :aria-label="label">
          <template v-if="groups?.length">
            <div v-for="group in groups" :key="group.key ?? group.label" class="account-workspace-nav-group">
              <p class="account-workspace-nav-group-label">{{ group.label }}</p>
              <div class="account-workspace-nav-links">
                <RouterLink v-for="link in group.links" :key="link.to" :to="link.to" @click="open = false">{{ link.label }}</RouterLink>
              </div>
            </div>
          </template>
          <div v-else-if="links?.length" class="account-workspace-nav-links">
            <RouterLink v-for="link in links" :key="link.to" :to="link.to" @click="open = false">{{ link.label }}</RouterLink>
          </div>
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
.account-workspace-bar { display: flex; align-items: center; justify-content: space-between; gap: var(--fsus-space-3); inline-size: min(76rem, 100%); min-block-size: 92px; margin-inline: auto; padding-inline: var(--fsus-space-6); }
.account-workspace.is-task-surface .account-workspace-bar { min-block-size: var(--fsus-menu-horizontal-height, 60px); }
.workspace-brand { display: inline-flex; align-items: center; min-inline-size: 0; min-block-size: var(--fsus-control-height); overflow: hidden; color: var(--fsus-color-text-primary); text-overflow: ellipsis; white-space: nowrap; }
.account-workspace.is-task-surface .workspace-brand { font-size: var(--fsus-typography-heading-sm-size); }
.account-workspace-actions { flex: 0 0 auto; display: flex; align-items: center; gap: var(--fsus-space-2); }
.account-workspace-header-actions { display: flex; align-items: center; gap: var(--fsus-space-3); }
.account-workspace-menu { display: none; min-block-size: var(--fsus-control-height); }
.account-workspace-frame { display: grid; grid-template-columns: 11.5rem minmax(0, 1fr); gap: var(--fsus-space-6); inline-size: min(76rem, 100%); margin-inline: auto; padding-inline: var(--fsus-space-6); }
.account-workspace-frame.is-single-column { grid-template-columns: minmax(0, 1fr); }
.account-workspace-nav, .account-workspace-drawer-nav { display: grid; align-content: start; gap: var(--fsus-space-4); }
.account-workspace-nav-group { display: grid; align-content: start; gap: var(--fsus-space-1); }
.account-workspace-nav-group-label { margin: 0; padding-inline: var(--fsus-space-3); font-size: var(--fsus-typography-caption-sm-size); font-weight: var(--fsus-typography-weight-medium); line-height: 1.5; color: var(--fsus-color-text-quiet); }
.account-workspace-nav-links { display: grid; align-content: start; gap: var(--fsus-space-1); }
.account-workspace-drawer { display: grid; align-content: start; gap: var(--fsus-space-4); }
.account-workspace-drawer-section { padding-block-start: var(--fsus-space-4); border-block-start: 1px solid var(--fsus-color-border-lighter); }
.account-workspace-drawer-section:first-child { padding-block-start: 0; border-block-start: 0; }
.account-workspace-drawer-actions { display: grid; gap: var(--fsus-space-2); }
.account-workspace-drawer-actions :slotted(*) { inline-size: 100%; margin: 0; }
.account-workspace-nav { padding-block: clamp(2.75rem, 8vw, 5rem); }
.account-workspace.is-task-surface .account-workspace-nav { position: sticky; inset-block-start: var(--fsus-menu-horizontal-height, 60px); align-self: start; padding-block: var(--fsus-space-5); }
.account-workspace-content { min-inline-size: 0; }
.account-workspace.is-task-surface .account-workspace-content { padding-block: var(--fsus-space-5) var(--fsus-space-8); }
.account-workspace-nav a, .account-workspace-drawer-nav a { position: relative; display: flex; align-items: center; min-block-size: var(--fsus-control-height-compact); padding-inline: var(--fsus-space-3); border-radius: var(--fsus-radius-navigation); color: var(--fsus-color-text-muted); font-size: var(--fsus-typography-body-md-size); line-height: 1.4; text-decoration: none; transition: color var(--fsus-motion-control) var(--fsus-motion-standard), background-color var(--fsus-motion-control) var(--fsus-motion-standard); }
.account-workspace-nav a:hover, .account-workspace-drawer-nav a:hover, .account-workspace-nav [aria-current="page"], .account-workspace-drawer-nav [aria-current="page"] { color: var(--fsus-color-text-primary); background: var(--fsus-color-fill-light); }
.account-workspace-nav a:focus-visible, .account-workspace-drawer-nav a:focus-visible { outline: 2px solid var(--fsus-color-action-primary); outline-offset: -2px; }
.account-workspace-nav [aria-current="page"], .account-workspace-drawer-nav [aria-current="page"] { font-weight: var(--fsus-typography-weight-medium); }
.account-workspace-nav [aria-current="page"]::before, .account-workspace-drawer-nav [aria-current="page"]::before { content: ""; position: absolute; inset-block: var(--fsus-space-2); inset-inline-start: 0; inline-size: 2px; border-radius: var(--fsus-radius-pill); background: var(--fsus-color-action-primary); }
@media (prefers-reduced-motion: reduce) {
  .account-workspace-nav a, .account-workspace-drawer-nav a { transition-duration: 1ms; }
}
@media (max-width: 767px), (pointer: coarse) {
  .account-workspace-nav a, .account-workspace-drawer-nav a { min-block-size: var(--fsus-control-height); }
}
@media (max-width: 767px) {
  .account-workspace-bar { min-block-size: 84px; padding-inline: var(--fsus-space-4); gap: var(--fsus-space-2); }
  .account-workspace.is-task-surface .account-workspace-bar { min-block-size: 56px; }
  .account-workspace-header-actions { display: none; }
  .account-workspace-menu { display: inline-flex; }
  .account-workspace-frame { display: block; padding-inline: 0; }
  .account-workspace-nav { display: none; }
  .account-workspace.is-task-surface .account-workspace-content { padding-inline: var(--fsus-space-4); padding-block: var(--fsus-space-4) var(--fsus-space-6); }
}
</style>
