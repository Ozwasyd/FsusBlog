<script setup lang="ts">
import { t } from '../siteLocale'
import { onMounted, onUnmounted, ref, shallowRef, type HTMLAttributes } from 'vue'
import { FsusAlert, FsusButton, FsusEmptyState, FsusMetadataItem, FsusMetadataRow, FsusResourceList, FsusResourceListItem, FsusSettingsSection, FsusSkeleton, FsusTag } from '@ozwasyd/fsusui'
import { ApiError } from '../../../Contracts/aeds'
import type { AdminSession } from '../../../Contracts/admin-identity'
import { readAdminSessionHistory, type AdminSessionHistoryRow } from '../../../Contracts/admin-session-history'
import { useDelayedBusy } from '../delayedBusy'

const props = defineProps<{ session: AdminSession; sessionSignal: AbortSignal }>()
const emit = defineEmits<{ sessionLost: [error: ApiError] }>()
const lifetime = new AbortController()
const history = shallowRef<readonly AdminSessionHistoryRow[] | null>(null)
const loading = ref(false)
const refreshLoading = useDelayedBusy(() => loading.value)
const failure = ref(false)
const stateLabel = (state: AdminSessionHistoryRow['state']) => ({ current: t('admin.sessionCurrent'), ended: t('admin.sessionEnded'), expired: t('admin.sessionExpired') })[state]
const stateTagType = (state: AdminSessionHistoryRow['state']) => ({ current: 'success', ended: 'info', expired: 'warning' } as const)[state]

onMounted(() => { void loadHistory() })
onUnmounted(() => lifetime.abort())

async function loadHistory() {
  if (loading.value || props.sessionSignal.aborted) return
  const session = props.session
  const signal = AbortSignal.any([lifetime.signal, props.sessionSignal])
  loading.value = true
  failure.value = false
  try {
    const records = await readAdminSessionHistory(session, signal)
    if (!signal.aborted && props.session === session && session.expiresAt > Date.now()) history.value = records
  } catch (error) {
    if (signal.aborted) return
    history.value = null
    if (error instanceof ApiError && error.status === 401) emit('sessionLost', error)
    else failure.value = true
  } finally {
    if (!signal.aborted) loading.value = false
  }
}
</script>

<template>
  <FsusSettingsSection
    class="admin-session-history"
    v-bind="{ 'data-fsus-density': 'compact', 'aria-labelledby': 'admin-session-history-heading' }">
    <header class="session-history-heading">
      <div>
        <h2 id="admin-session-history-heading">{{ t('admin.sessionHistory') }}</h2>
        <p>{{ t('admin.sessionHistorySummary') }}</p>
      </div>
      <FsusButton variant="ghost" :loading="refreshLoading" @click="loadHistory">{{ t('account.inboxRefresh') }}</FsusButton>
    </header>
    <FsusAlert v-if="failure" :title="t('admin.sessionHistoryFailed')" tone="danger" :closable="false" show-icon />
    <FsusSkeleton v-else-if="loading && !history" :rows="2" animated />
    <FsusEmptyState v-else-if="history?.length === 0" :title="t('admin.noSessionHistory')" role="status" />
    <FsusResourceList v-else-if="history" v-bind="({ 'data-fsus-density': 'compact' }) as HTMLAttributes">
      <FsusResourceListItem
        v-for="(row, index) in history"
        :key="index"
        :title="`${t('admin.signedIn')} · ${new Date(row.startedAt).toLocaleString()}`"
        v-bind="{ 'data-fsus-density': 'compact' }">
        <div class="session-history-meta">
          <FsusTag size="sm" :tone="stateTagType(row.state)">{{ stateLabel(row.state) }}</FsusTag>
          <FsusMetadataRow v-bind="{ 'data-fsus-density': 'compact' }">
            <FsusMetadataItem :label="t('admin.scheduledExpiry')">
              <time :datetime="new Date(row.expiresAt).toISOString()">{{ new Date(row.expiresAt).toLocaleString() }}</time>
            </FsusMetadataItem>
            <FsusMetadataItem v-if="row.state === 'ended' && row.endedAt !== null" :label="t('admin.endedAt')">
              <time :datetime="new Date(row.endedAt).toISOString()">{{ new Date(row.endedAt).toLocaleString() }}</time>
            </FsusMetadataItem>
          </FsusMetadataRow>
        </div>
      </FsusResourceListItem>
    </FsusResourceList>
  </FsusSettingsSection>
</template>

<style scoped>
.admin-session-history { min-width: 0; }
.session-history-heading { display: flex; flex-wrap: wrap; align-items: flex-start; justify-content: space-between; gap: var(--fsus-space-3); margin-block-end: var(--fsus-space-4); }
.session-history-heading > div { flex: 1 1 16rem; min-width: 0; }
.session-history-heading h2 { margin: 0; font-size: var(--fsus-typography-heading-sm-size); }
.session-history-heading p { margin: var(--fsus-space-1) 0 0; font-size: var(--fsus-typography-caption-md-size); color: var(--fsus-color-text-quiet); }
.session-history-meta { display: flex; flex-wrap: wrap; align-items: center; gap: var(--fsus-space-2) var(--fsus-space-3); }
</style>
