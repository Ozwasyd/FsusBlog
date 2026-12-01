<script setup lang="ts">
import { ref } from 'vue'
import { FsusTabPane, FsusTabs } from '@ozwasyd/fsusui'
import type { AdminSession } from '../../../Contracts/admin-identity'
import { t } from '../siteLocale'
import AdminModerationControls from './AdminModerationControls.vue'
import AdminAppealReview from './AdminAppealReview.vue'
import AdminInbox from './AdminInbox.vue'
import AdminReaderGovernance from './AdminReaderGovernance.vue'
import AdminRiskReadiness from './AdminRiskReadiness.vue'
import AdminV3ModerationPolicyPanel from './AdminV3ModerationPolicyPanel.vue'
import AdminV3AnonGovernancePanel from './AdminV3AnonGovernancePanel.vue'

defineProps<{
  session: AdminSession
  sessionSignal: AbortSignal
  showRiskControls?: boolean
}>()
const emit = defineEmits<{ 'session-lost': [error: unknown] }>()
const selected = ref<string | number>('queue')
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
        :session-signal="sessionSignal"
        @session-lost="emit('session-lost', $event)"
      />
    </FsusTabPane>
    <FsusTabPane name="inbox" :label="t('admin.inbox.m1')">
      <AdminInbox
        :session-signal="sessionSignal"
        @session-lost="emit('session-lost', $event)"
      />
    </FsusTabPane>
    <FsusTabPane name="readers" :label="t('admin.readers.tab')">
      <AdminReaderGovernance
        :session="session"
        :session-signal="sessionSignal"
        @session-lost="emit('session-lost', $event)"
      />
    </FsusTabPane>
    <FsusTabPane v-if="showRiskControls" name="protection" :label="t('admin.riskControls')">
      <AdminRiskReadiness
        :session="session"
        :session-signal="sessionSignal"
        @session-lost="emit('session-lost', $event)"
      />
    </FsusTabPane>
    <FsusTabPane name="v3-filter-policies" :label="t('admin.v3.mod.tab')">
      <AdminV3ModerationPolicyPanel
        :session-signal="sessionSignal"
        @session-lost="emit('session-lost', $event)"
      />
    </FsusTabPane>
    <FsusTabPane name="v3-anon-governance" :label="t('admin.v3.mod.anonTab')">
      <AdminV3AnonGovernancePanel
        :session-signal="sessionSignal"
        @session-lost="emit('session-lost', $event)"
      />
    </FsusTabPane>
  </FsusTabs>
</template>

<style scoped>
.admin-interaction-tabs { min-width: 0; }
</style>
