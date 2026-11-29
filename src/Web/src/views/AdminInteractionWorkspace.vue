<script setup lang="ts">
import { reactive, ref, watch } from 'vue'
import { FsusTabPane, FsusTabs } from '@ozwasyd/fsusui'
import type { AdminSession } from '../../../Contracts/admin-identity'
import { t } from '../siteLocale'
import AdminModerationControls from './AdminModerationControls.vue'
import AdminAppealReview from './AdminAppealReview.vue'
import AdminInbox from './AdminInbox.vue'
import AdminReaderGovernance from './AdminReaderGovernance.vue'
import AdminRiskReadiness from './AdminRiskReadiness.vue'

defineProps<{
  session: AdminSession
  sessionSignal: AbortSignal
  showRiskControls?: boolean
}>()
const emit = defineEmits<{ 'session-lost': [error: unknown] }>()
const selected = ref<string | number>('queue')
const visited = reactive(new Set<string | number>(['queue']))
watch(selected, value => visited.add(value), { flush: 'sync' })
</script>

<template>
  <FsusTabs v-model="selected" class="admin-interaction-tabs">
    <FsusTabPane name="queue" :label="t('admin.moderation.m32')" />
    <FsusTabPane name="appeals" :label="t('admin.appeals.m1')" />
    <FsusTabPane name="inbox" :label="t('admin.inbox.m1')" />
    <FsusTabPane name="readers" :label="t('admin.readers.tab')" />
    <FsusTabPane v-if="showRiskControls" name="protection" :label="t('admin.riskControls')" />
  </FsusTabs>
  <section v-if="visited.has('queue')" v-show="selected === 'queue'" role="region" :aria-label="t('admin.moderation.m32')" class="admin-interaction-panel">
      <AdminModerationControls
        :session-signal="sessionSignal"
        @session-lost="emit('session-lost', $event)"
      />
      </section>
  <section v-if="visited.has('appeals')" v-show="selected === 'appeals'" role="region" :aria-label="t('admin.appeals.m1')" class="admin-interaction-panel">
      <AdminAppealReview
        :session-signal="sessionSignal"
        @session-lost="emit('session-lost', $event)"
      />
      </section>
  <section v-if="visited.has('inbox')" v-show="selected === 'inbox'" role="region" :aria-label="t('admin.inbox.m1')" class="admin-interaction-panel">
      <AdminInbox
        v-if="selected === 'inbox'"
        :session-signal="sessionSignal"
        @session-lost="emit('session-lost', $event)"
      />
      </section>
  <section v-if="visited.has('readers')" v-show="selected === 'readers'" role="region" :aria-label="t('admin.readers.tab')" class="admin-interaction-panel">
      <AdminReaderGovernance
        :session="session"
        :session-signal="sessionSignal"
        @session-lost="emit('session-lost', $event)"
      />
      </section>
  <section v-if="visited.has('protection') && showRiskControls" v-show="selected === 'protection'" role="region" :aria-label="t('admin.riskControls')" class="admin-interaction-panel">
      <AdminRiskReadiness
        v-if="selected === 'protection'"
        :session="session"
        :session-signal="sessionSignal"
        @session-lost="emit('session-lost', $event)"
      />
      </section>
</template>

<style scoped>
.admin-interaction-tabs { min-width: 0; }
</style>
