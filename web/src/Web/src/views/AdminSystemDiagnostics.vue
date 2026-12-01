<script setup lang="ts">
import { computed, onMounted, ref, shallowRef } from 'vue'
import {
  FsusAlert, FsusButton, FsusCopyableDetail, FsusDiagnosticsList,
  FsusKeyValueGrid, FsusKeyValueItem, FsusSettingsSection, FsusSkeleton, FsusStatusSummary, FsusTag,
} from '@ozwasyd/fsusui'
import { ApiError } from '../../../Contracts/aeds'
import { readAdminCluster } from '../../../Contracts/admin-cluster'
import { readAdminAuthority, readAdminOperations, type AdminAuthority, type AdminOperationsStatus, type AdminSession } from '../../../Contracts/admin-identity'
import { useDelayedBusy } from '../delayedBusy'
import { siteLocale, t, type MessageKey } from '../siteLocale'
import { isAdminSessionLost, useAdminRequests } from './adminSessionClear'

type RuntimeDiagnostics = Readonly<{
  operations: AdminOperationsStatus
  cluster: Awaited<ReturnType<typeof readAdminCluster>>
}>

const props = defineProps<{ session: AdminSession; sessionSignal: AbortSignal }>()
const emit = defineEmits<{
  'session-lost': [error: ApiError]
  'authority-changed': [authority: AdminAuthority]
}>()

const state = shallowRef<RuntimeDiagnostics | null>(null)
const busy = ref(false)
const checkLoading = useDelayedBusy(() => busy.value)
const error = ref<MessageKey | ''>('')

const snapshotReady = computed(() => Boolean(state.value?.operations.snapshotReady && state.value?.cluster.snapshotReady))
const pendingCount = computed(() => state.value?.operations.pendingPublicationEvents ?? 0n)
const hasPending = computed(() => pendingCount.value > 0n)
const summaryTone = computed<'success' | 'warning'>(() => (snapshotReady.value && !hasPending.value ? 'success' : 'warning'))
const shortVersion = computed(() => formatShortVersion(state.value?.cluster.buildVersion ?? ''))

function formatShortVersion(version: string): string {
  const plus = version.indexOf('+')
  if (plus < 0) return version
  const meta = version.slice(plus + 1)
  return meta.length > 8 ? `${version.slice(0, plus)}+${meta.slice(0, 8)}` : version
}

function formatTime(unixMs: number): string {
  return new Date(unixMs).toLocaleString(siteLocale.value)
}

const requests = useAdminRequests(() => [props.session, props.sessionSignal] as const, () => {
  state.value = null
  busy.value = false
  error.value = ''
})

async function check(force = true) {
  if (props.sessionSignal.aborted || (!force && busy.value)) return
  const activeSession = props.session
  const req = requests.start()
  const live = () => req.isCurrent() && !req.signal.aborted && props.session === activeSession
  busy.value = true
  error.value = ''
  try {
    const [operations, cluster] = await Promise.all([
      readAdminOperations(activeSession, req.signal),
      readAdminCluster(activeSession, req.signal),
    ])
    if (!live()) return
    const observed = await readAdminAuthority(req.signal)
    if (!live()) return
    if (observed.status !== 'active' || observed.session.permissionSession !== activeSession.permissionSession) {
      state.value = null
      emit('authority-changed', observed)
      return
    }
    state.value = { operations, cluster }
  } catch (cause) {
    if (!live()) return
    state.value = null
    if (isAdminSessionLost(cause)) {
      const observed = await readAdminAuthority(req.signal).catch(() => null)
      if (!live()) return
      if (observed?.status === 'signed-out') { emit('session-lost', cause); return }
      if (observed && (observed.status !== 'active' || observed.session.permissionSession !== activeSession.permissionSession)) {
        emit('authority-changed', observed)
        return
      }
    }
    if (force || !(cause instanceof ApiError && cause.status === 403)) error.value = 'admin.runtimeFailed'
  } finally {
    if (req.finish()) busy.value = false
  }
}

onMounted(() => { void check(false) })
</script>

<template>
  <FsusSettingsSection class="admin-runtime" v-bind="{ 'aria-busy': busy, 'data-fsus-density': 'compact', 'aria-labelledby': 'admin-runtime-heading' }">
    <header class="runtime-heading">
      <div>
        <h2 id="admin-runtime-heading">{{ t('admin.runtimeTitle') }}</h2>
        <p>{{ t('admin.runtimeSummary') }}</p>
      </div>
      <FsusButton variant="ghost" :loading="checkLoading" @click="check(true)">{{ t('admin.runtimeRecheck') }}</FsusButton>
    </header>
    <FsusAlert v-if="error" :title="t(error)" tone="danger" :closable="false" show-icon />
    <div v-if="state" class="runtime-body" aria-live="polite">
      <FsusStatusSummary :tone="summaryTone"
        :label="snapshotReady ? t('admin.runtimeHealthy') : t('admin.runtimePreparing')" v-bind="{ 'data-fsus-density': 'compact' }">
        <FsusTag size="sm" :tone="snapshotReady ? (hasPending ? 'warning' : 'success') : 'warning'">
          {{ snapshotReady ? t('admin.snapshotReadySummary') : t('admin.snapshotNotReadySummary') }}
        </FsusTag>
        <span class="runtime-checked">
          {{ t('admin.runtimeLastChecked') }} ·
          <time :datetime="new Date(state.cluster.observedAt).toISOString()">{{ formatTime(state.cluster.observedAt) }}</time>
        </span>
      </FsusStatusSummary>
      <FsusKeyValueGrid v-bind="{ 'data-fsus-density': 'compact' }">
        <FsusKeyValueItem :label="t('admin.runtimeSyncLabel')" :value="hasPending ? t('admin.runtimePendingCount', { count: pendingCount.toString() }) : t('admin.runtimeAllSynced')" />
        <FsusKeyValueItem :label="t('admin.runtimeVersionLabel')"><code>{{ shortVersion }}</code></FsusKeyValueItem>
        <FsusKeyValueItem :label="t('admin.processStart')">
          <time :datetime="new Date(state.cluster.startedAt).toISOString()">{{ formatTime(state.cluster.startedAt) }}</time>
        </FsusKeyValueItem>
      </FsusKeyValueGrid>
      <FsusDiagnosticsList v-bind="{ 'data-fsus-density': 'compact' }">
        <li class="runtime-detail-item">
          <details>
            <summary>{{ t('admin.runtimeTechnicalDetails') }}</summary>
            <div class="runtime-technical">
              <FsusKeyValueGrid v-bind="{ 'data-fsus-density': 'compact' }">
                <FsusKeyValueItem :label="t('admin.runtimeSyncedCursor')"><code>{{ state.operations.publicationWatermark.toString() }}</code></FsusKeyValueItem>
                <FsusKeyValueItem :label="t('admin.runtimeLeaseCheck')" :value="t('admin.runtimeLeaseAge', { age: state.cluster.leaseAgeMs })" />
                <FsusKeyValueItem v-if="state.cluster.nodeId" :label="t('admin.nodeLabel')" :value="state.cluster.nodeId" />
                <FsusKeyValueItem v-if="state.operations.oldestPendingAt !== null" :label="t('admin.oldestPendingEvent')">
                  <time :datetime="new Date(state.operations.oldestPendingAt).toISOString()">{{ formatTime(state.operations.oldestPendingAt) }}</time>
                </FsusKeyValueItem>
              </FsusKeyValueGrid>
              <div class="runtime-identifiers">
                <div v-for="[label, value] in ([['admin.buildVersion', state.cluster.buildVersion], ['admin.instanceId', state.cluster.instanceId]] as const)" :key="label" class="runtime-identifier">
                  <span class="runtime-identifier-label">{{ t(label) }}</span>
                  <FsusCopyableDetail :key="value" :value="value" :copy-label="t('admin.copy')"
                    :copied-label="t('admin.copied')" :copy-error-label="t('admin.copyFailed')" />
                </div>
              </div>
            </div>
          </details>
        </li>
      </FsusDiagnosticsList>
    </div>
    <FsusSkeleton v-else-if="checkLoading && !error" :rows="2" animated />
  </FsusSettingsSection>
</template>

<style scoped>
.admin-runtime { min-width: 0; }
.runtime-heading { display: flex; flex-wrap: wrap; align-items: flex-start; justify-content: space-between; gap: var(--fsus-space-3); margin-block-end: var(--fsus-space-4); }
.runtime-heading > div { flex: 1 1 16rem; min-width: 0; }
.runtime-heading h2 { margin: 0; font-size: var(--fsus-typography-heading-sm-size); }
.runtime-heading p { margin: var(--fsus-space-1) 0 0; font-size: var(--fsus-typography-caption-md-size); color: var(--fsus-color-text-quiet); }
.runtime-checked { color: var(--fsus-color-text-muted); font-size: var(--fsus-typography-caption-md-size); }
.runtime-detail-item { list-style: none; }
.runtime-detail-item summary { cursor: pointer; }
.runtime-detail-item details[open] > summary { margin-block-end: var(--fsus-space-3); }
.runtime-body, .runtime-technical { display: grid; gap: var(--fsus-space-3); min-width: 0; }
.runtime-identifiers { display: grid; grid-template-columns: repeat(auto-fit, minmax(min(100%, 20rem), 1fr)); gap: var(--fsus-space-3) var(--fsus-space-4); min-width: 0; }
.runtime-identifier { display: grid; gap: var(--fsus-space-1); min-width: 0; }
.runtime-identifier-label { color: var(--fsus-color-text-quiet); font-size: var(--fsus-typography-caption-sm-size); font-weight: 500; line-height: 1.45; }
</style>
