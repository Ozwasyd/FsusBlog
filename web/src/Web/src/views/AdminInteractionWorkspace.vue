<script setup lang="ts">
import { defineAsyncComponent, reactive, ref, watch } from 'vue'
import { FsusTabPane, FsusTabs } from '@ozwasyd/fsusui'
import type { AdminSession } from '../../../Contracts/admin-identity'
import { t } from '../siteLocale'
import AdminModerationControls from './AdminModerationControls.vue'

const AdminAppealReview = defineAsyncComponent(() => import('./AdminAppealReview.vue'))
const AdminInbox = defineAsyncComponent(() => import('./AdminInbox.vue'))
const AdminReaderGovernance = defineAsyncComponent(() => import('./AdminReaderGovernance.vue'))
const AdminRiskReadiness = defineAsyncComponent(() => import('./AdminRiskReadiness.vue'))
const AdminV3ModerationPolicyPanel = defineAsyncComponent(() => import('./AdminV3ModerationPolicyPanel.vue'))
const AdminV3AnonGovernancePanel = defineAsyncComponent(() => import('./AdminV3AnonGovernancePanel.vue'))

defineProps<{
  session: AdminSession
  sessionSignal: AbortSignal
  showRiskControls?: boolean
}>()
const emit = defineEmits<{ 'session-lost': [error: unknown] }>()
const selected = ref<string | number>('queue')
const visited = reactive<Record<string, boolean>>({ queue: true })
watch(selected, tab => { visited[String(tab)] = true })
</script>

<template>
  <FsusTabs v-model="selected" class="admin-interaction-tabs">
    <FsusTabPane name="queue" :label="t('admin.moderation.m32')">
      <AdminModerationControls
        :session-signal="sessionSignal"
        @session-lost="emit('session-lost', $event)"
      />
    </FsusTabPane>
    <FsusTabPane name="appeals" :label="t('admin.appeals.m1')">
      <AdminAppealReview
        v-if="visited.appeals"
        :session-signal="sessionSignal"
        @session-lost="emit('session-lost', $event)"
      />
    </FsusTabPane>
    <FsusTabPane name="inbox" :label="t('admin.inbox.m1')">
      <AdminInbox
        v-if="visited.inbox"
        :session-signal="sessionSignal"
        @session-lost="emit('session-lost', $event)"
      />
    </FsusTabPane>
    <FsusTabPane name="readers" :label="t('admin.readers.tab')">
      <AdminReaderGovernance
        v-if="visited.readers"
        :session="session"
        :session-signal="sessionSignal"
        @session-lost="emit('session-lost', $event)"
      />
    </FsusTabPane>
    <FsusTabPane v-if="showRiskControls" name="protection" :label="t('admin.riskControls')">
      <AdminRiskReadiness
        v-if="visited.protection"
        :session="session"
        :session-signal="sessionSignal"
        @session-lost="emit('session-lost', $event)"
      />
    </FsusTabPane>
    <FsusTabPane name="v3-filter-policies" :label="t('admin.v3.mod.tab')">
      <AdminV3ModerationPolicyPanel
        v-if="visited['v3-filter-policies']"
        :session-signal="sessionSignal"
        @session-lost="emit('session-lost', $event)"
      />
    </FsusTabPane>
    <FsusTabPane name="v3-anon-governance" :label="t('admin.v3.mod.anonTab')">
      <AdminV3AnonGovernancePanel
        v-if="visited['v3-anon-governance']"
        :session-signal="sessionSignal"
        @session-lost="emit('session-lost', $event)"
      />
    </FsusTabPane>
  </FsusTabs>
</template>

<style scoped>
.admin-interaction-tabs { min-width: 0; }
</style>
