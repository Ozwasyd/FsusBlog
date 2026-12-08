<script setup lang="ts">
import { defineAsyncComponent, reactive, ref, watch } from 'vue'
import { FsusTabPane, FsusTabs } from '@ozwasyd/fsusui'
import type { AdminAuthority, AdminSession } from '../../contracts/admin-identity'
import { t } from '../siteLocale'
import AdminSiteTraffic from './AdminSiteTraffic.vue'

const AdminSiteConfig = defineAsyncComponent(() => import('./AdminSiteConfig.vue'))
const AdminAppearance = defineAsyncComponent(() => import('./AdminAppearance.vue'))
const AdminSitePages = defineAsyncComponent(() => import('./AdminSitePages.vue'))
const AdminSystemDiagnostics = defineAsyncComponent(() => import('./AdminSystemDiagnostics.vue'))

const props = defineProps<{ session: AdminSession; sessionSignal: AbortSignal }>()
const emit = defineEmits<{
  'session-lost': [error: unknown]
  'authority-changed': [authority: AdminAuthority]
}>()

const selected = ref<string | number>('traffic')
const visited = reactive<Record<string, boolean>>({ traffic: true })

watch(selected, tab => {
  visited[String(tab)] = true
})

watch(
  () => [props.session.siteConfigEnabled, props.session.appearanceEnabled] as const,
  ([configEnabled, appearanceEnabled]) => {
    if (selected.value === 'config' && !configEnabled) selected.value = 'traffic'
    if (selected.value === 'appearance' && !appearanceEnabled) selected.value = 'traffic'
  },
)
</script>

<template>
  <FsusTabs v-model="selected" class="admin-site-tabs">
    <FsusTabPane name="traffic" :label="t('admin.traffic.title')">
      <AdminSiteTraffic
        :session="session"
        :session-signal="sessionSignal"
        @session-lost="emit('session-lost', $event)"
      />
    </FsusTabPane>
    <FsusTabPane v-if="session.siteConfigEnabled" name="config" :label="t('admin.siteConfig.title')">
      <AdminSiteConfig
        v-if="visited.config"
        :session-signal="sessionSignal"
        @session-lost="emit('session-lost', $event)"
      />
    </FsusTabPane>
    <FsusTabPane v-if="session.appearanceEnabled" name="appearance" :label="t('admin.siteAppearance')">
      <AdminAppearance
        v-if="visited.appearance"
        :session-signal="sessionSignal"
        @session-lost="emit('session-lost', $event)"
      />
    </FsusTabPane>
    <FsusTabPane name="pages" :label="t('admin.sitePages')">
      <AdminSitePages
        v-if="visited.pages"
        :session-signal="sessionSignal"
        @session-lost="emit('session-lost', $event)"
      />
    </FsusTabPane>
    <FsusTabPane name="diagnostics" :label="t('admin.runtimeTitle')">
      <AdminSystemDiagnostics
        v-if="visited.diagnostics"
        :session="session"
        :session-signal="sessionSignal"
        @session-lost="emit('session-lost', $event)"
        @authority-changed="emit('authority-changed', $event)"
      />
    </FsusTabPane>
  </FsusTabs>
</template>

<style scoped>
.admin-site-tabs { min-inline-size: 0; }
</style>
