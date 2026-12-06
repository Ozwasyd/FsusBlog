<script setup lang="ts">
import type { HTMLAttributes } from 'vue'
import { onMounted, reactive, ref, shallowRef, watch } from 'vue'
import {
  FsusAlert, FsusButton, FsusCopyableDetail, FsusEmptyState, FsusInlineActions, FsusInput,
  FsusKeyValueGrid, FsusKeyValueItem, FsusResourceList, FsusResourceListItem,
  FsusSettingsSection, FsusSkeleton, FsusStatusSummary, FsusTabPane, FsusTabs, FsusTag,
} from '@ozwasyd/fsusui'
import {
  v3OpsApi,
  type V3AuthorAnalytics, type V3CacheDiagnostics, type V3ClusterNode, type V3ClusterStatus,
  type V3DangerousOpsPolicy, type V3DeploymentStatus, type V3IntegrityReport, type V3OpsBackupSummary, type V3OpsHealth,
} from '../../../Contracts/v3-ops'
import {
  v3ExtensionsApi,
  type V3CustomizationProfile, type V3FontRecord, type V3PluginHookTestResult,
  type V3PluginRecord, type V3ThemeRecord,
} from '../../../Contracts/v3-extensions'
import { siteLocale, t, type MessageKey } from '../siteLocale'
import { getMediumShortDateTimeFormatter } from '../dateFormatCache'
import { isAdminSessionLost, useAdminRequests } from './adminSessionClear'

const props = defineProps<{ sessionSignal: AbortSignal }>()
const emit = defineEmits<{ 'session-lost': [error: unknown] }>()

const activeTab = ref<string | number>('cluster')
const loading = ref(false)
const actionBusy = ref(false)
const error = ref<MessageKey | ''>('')
const notice = ref('')

// Cluster & Deployment
const clusterStatus = shallowRef<V3ClusterStatus | null>(null)
const clusterNodes = shallowRef<readonly V3ClusterNode[]>([])
const deployStatus = shallowRef<V3DeploymentStatus | null>(null)
const releaseForm = reactive({ releaseId: '', version: '', gitSha: '' })

// Cache, Health, Backup, Integrity, Analytics
const cacheDiag = shallowRef<V3CacheDiagnostics | null>(null)
const evictKey = ref('')
const opsHealth = shallowRef<V3OpsHealth | null>(null)
const backupSummary = shallowRef<V3OpsBackupSummary | null>(null)
const dangerousPolicy = shallowRef<V3DangerousOpsPolicy | null>(null)
const integrity = shallowRef<V3IntegrityReport | null>(null)
const analytics = shallowRef<V3AuthorAnalytics | null>(null)

// Plugins
const plugins = shallowRef<readonly V3PluginRecord[]>([])
const supportedHooks = shallowRef<readonly string[]>([])
const pluginForm = reactive({
  id: '',
  runtime: 'js' as 'js' | 'lua',
  name: '',
  version: '1.0.0',
  hook: 'markdown.render.before',
  sourceCode: 'function onHook(payload) { return { ok: true, payload }; }',
})
const testHookForm = reactive({ pluginId: '', hook: 'markdown.render.before', payloadJson: '{"text":"hello"}' })
const hookTestResult = shallowRef<V3PluginHookTestResult | null>(null)

// Themes, Fonts, Customization & Vault
const themes = shallowRef<readonly V3ThemeRecord[]>([])
const fonts = shallowRef<readonly V3FontRecord[]>([])
const profiles = shallowRef<readonly V3CustomizationProfile[]>([])
const themeForm = reactive({ id: '', version: '1.0.0', css: ':root { --site-accent: #1f4e79; }' })
const fontForm = reactive({ id: '', version: '1.0.0', family: '' })
const profileForm = reactive({ id: 'default', name: 'Default Profile', draftJson: '{}' })
const vaultDir = ref('')
const vaultResult = shallowRef<{ syncedNow: number; totalSynced: number } | null>(null)

const loadedTabs = new Set<string>()

const requests = useAdminRequests(() => props.sessionSignal, () => {
  loadedTabs.clear()
  clusterStatus.value = null
  clusterNodes.value = []
  deployStatus.value = null
  cacheDiag.value = null
  opsHealth.value = null
  backupSummary.value = null
  dangerousPolicy.value = null
  integrity.value = null
  analytics.value = null
  plugins.value = []
  themes.value = []
  fonts.value = []
  profiles.value = []
})

function handleError(cause: unknown, fallbackKey: MessageKey) {
  if (isAdminSessionLost(cause)) {
    emit('session-lost', cause)
    return
  }
  error.value = fallbackKey
}

async function loadTab(tabName: string, force = false) {
  if (props.sessionSignal.aborted) return
  if (!force && loadedTabs.has(tabName)) return
  const req = requests.start()
  loading.value = true
  error.value = ''
  try {
    if (tabName === 'cluster') {
      const [cs, cn, ds] = await Promise.all([
        v3OpsApi.clusterStatus(req.signal),
        v3OpsApi.clusterNodes(req.signal),
        v3OpsApi.deploymentStatus(req.signal),
      ])
      if (!req.isCurrent() || req.signal.aborted) return
      clusterStatus.value = cs
      clusterNodes.value = cn.nodes
      deployStatus.value = ds
    } else if (tabName === 'runtime') {
      const [cd, hl, bk, dp, ig, an] = await Promise.all([
        v3OpsApi.cacheDiagnostics(req.signal),
        v3OpsApi.health(req.signal),
        v3OpsApi.backupSummary(req.signal),
        v3OpsApi.dangerousOpsPolicy(req.signal),
        v3OpsApi.integrityReport(req.signal),
        v3OpsApi.analytics(req.signal),
      ])
      if (!req.isCurrent() || req.signal.aborted) return
      cacheDiag.value = cd
      opsHealth.value = hl
      backupSummary.value = bk
      dangerousPolicy.value = dp
      integrity.value = ig
      analytics.value = an
    } else if (tabName === 'plugins') {
      const pl = await v3ExtensionsApi.listPlugins(req.signal)
      if (!req.isCurrent() || req.signal.aborted) return
      plugins.value = pl.plugins
      supportedHooks.value = pl.supportedHooks
      if (!testHookForm.pluginId && pl.plugins.length > 0) testHookForm.pluginId = pl.plugins[0].id
    } else if (tabName === 'themes') {
      const [th, fn, pr] = await Promise.all([
        v3ExtensionsApi.listThemes(req.signal),
        v3ExtensionsApi.listFonts(req.signal),
        v3ExtensionsApi.listCustomizationProfiles(req.signal),
      ])
      if (!req.isCurrent() || req.signal.aborted) return
      themes.value = th.themes
      fonts.value = fn.fonts
      profiles.value = pr.profiles
    }
    loadedTabs.add(tabName)
  } catch (cause) {
    if (!req.signal.aborted) handleError(cause, 'admin.v3.loadFailed')
  } finally {
    if (req.finish()) loading.value = false
  }
}

function refreshCurrentTab() {
  void loadTab(String(activeTab.value), true)
}

async function runAction(task: (signal: AbortSignal) => Promise<void>, successMsg?: string) {
  if (actionBusy.value || props.sessionSignal.aborted) return
  const signal = requests.signal()
  actionBusy.value = true
  error.value = ''
  notice.value = ''
  try {
    await task(signal)
    if (!signal.aborted && successMsg) notice.value = successMsg
  } catch (cause) {
    if (!signal.aborted) handleError(cause, 'admin.v3.actionFailed')
  } finally {
    actionBusy.value = false
  }
}

async function refreshCluster(signal: AbortSignal) {
  const [cs, cn, ds] = await Promise.all([
    v3OpsApi.clusterStatus(signal),
    v3OpsApi.clusterNodes(signal),
    v3OpsApi.deploymentStatus(signal),
  ])
  if (signal.aborted) return
  clusterStatus.value = cs
  clusterNodes.value = cn.nodes
  deployStatus.value = ds
}

async function refreshCacheAndIntegrity(signal: AbortSignal) {
  const [cd, hl, ig] = await Promise.all([
    v3OpsApi.cacheDiagnostics(signal),
    v3OpsApi.health(signal),
    v3OpsApi.integrityReport(signal),
  ])
  if (signal.aborted) return
  cacheDiag.value = cd
  opsHealth.value = hl
  integrity.value = ig
}

async function refreshPlugins(signal: AbortSignal) {
  const pl = await v3ExtensionsApi.listPlugins(signal)
  if (signal.aborted) return
  plugins.value = pl.plugins
  supportedHooks.value = pl.supportedHooks
  if (!testHookForm.pluginId && pl.plugins.length > 0) testHookForm.pluginId = pl.plugins[0].id
}

async function refreshAppearance(signal: AbortSignal) {
  const [th, fn, pr] = await Promise.all([
    v3ExtensionsApi.listThemes(signal),
    v3ExtensionsApi.listFonts(signal),
    v3ExtensionsApi.listCustomizationProfiles(signal),
  ])
  if (signal.aborted) return
  themes.value = th.themes
  fonts.value = fn.fonts
  profiles.value = pr.profiles
}

async function toggleNodeDrain(node: V3ClusterNode) {
  await runAction(async signal => {
    await v3OpsApi.drainNode(node.nodeId, node.status !== 'draining', signal)
    await refreshCluster(signal)
  }, t('admin.v3.saved'))
}

async function toggleReadOnlyFence() {
  await runAction(async signal => {
    await v3OpsApi.toggleReadOnlyFence(undefined, signal)
    await refreshCluster(signal)
  }, t('admin.v3.saved'))
}

async function activateRelease() {
  if (!releaseForm.releaseId.trim()) return
  await runAction(async signal => {
    await v3OpsApi.activateRelease({
      releaseId: releaseForm.releaseId.trim(),
      version: releaseForm.version.trim() || releaseForm.releaseId.trim(),
      gitSha: releaseForm.gitSha.trim(),
    }, signal)
    releaseForm.releaseId = ''
    releaseForm.version = ''
    releaseForm.gitSha = ''
    await refreshCluster(signal)
  }, t('admin.v3.saved'))
}

async function drainCurrentRelease() {
  await runAction(async signal => {
    await v3OpsApi.drainRelease(deployStatus.value?.activeReleaseId, signal)
    await refreshCluster(signal)
  }, t('admin.v3.saved'))
}

async function runCacheAction(action: 'warm' | 'clear' | 'evict') {
  await runAction(async signal => {
    await v3OpsApi.cacheAction(action, action === 'evict' ? evictKey.value.trim() : undefined, signal)
    if (action === 'evict') evictKey.value = ''
    await refreshCacheAndIntegrity(signal)
  }, t('admin.v3.saved'))
}

async function runIntegrityFix() {
  await runAction(async signal => {
    integrity.value = await v3OpsApi.fixIntegrity(signal)
    await refreshCacheAndIntegrity(signal)
  }, t('admin.v3.saved'))
}

async function installPlugin() {
  if (!pluginForm.id.trim() || !pluginForm.sourceCode.trim()) return
  await runAction(async signal => {
    await v3ExtensionsApi.installPlugin({
      id: pluginForm.id.trim(),
      runtime: pluginForm.runtime,
      name: pluginForm.name.trim() || pluginForm.id.trim(),
      version: pluginForm.version.trim() || '1.0.0',
      sourceCode: pluginForm.sourceCode,
      hooks: pluginForm.hook ? [pluginForm.hook] : [],
      capabilities: [],
    }, signal)
    testHookForm.pluginId = pluginForm.id.trim()
    await refreshPlugins(signal)
  }, t('admin.v3.saved'))
}

async function runPluginAction(id: string, action: 'enable' | 'disable' | 'quarantine' | 'release') {
  await runAction(async signal => {
    await v3ExtensionsApi.pluginAction(id, action, undefined, signal)
    await refreshPlugins(signal)
  }, t('admin.v3.saved'))
}

async function removePlugin(id: string) {
  await runAction(async signal => {
    await v3ExtensionsApi.deletePlugin(id, signal)
    await refreshPlugins(signal)
  }, t('admin.v3.saved'))
}

async function runPluginHookTest() {
  if (!testHookForm.pluginId) return
  await runAction(async signal => {
    const parsed = JSON.parse(testHookForm.payloadJson || '{}') as Record<string, unknown>
    hookTestResult.value = await v3ExtensionsApi.testPluginHook(testHookForm.pluginId, testHookForm.hook, parsed, signal)
  })
}

async function registerTheme() {
  if (!themeForm.id.trim()) return
  await runAction(async signal => {
    await v3ExtensionsApi.registerTheme({
      id: themeForm.id.trim(),
      version: themeForm.version.trim() || '1.0.0',
      css: themeForm.css,
    }, signal)
    themeForm.id = ''
    await refreshAppearance(signal)
  }, t('admin.v3.saved'))
}

async function activateTheme(id: string) {
  await runAction(async signal => {
    await v3ExtensionsApi.activateTheme(id, signal)
    await refreshAppearance(signal)
  }, t('admin.v3.saved'))
}

async function registerFont() {
  if (!fontForm.id.trim()) return
  await runAction(async signal => {
    await v3ExtensionsApi.registerFont({
      id: fontForm.id.trim(),
      version: fontForm.version.trim() || '1.0.0',
      family: fontForm.family.trim() || fontForm.id.trim(),
    }, signal)
    fontForm.id = ''
    fontForm.family = ''
    await refreshAppearance(signal)
  }, t('admin.v3.saved'))
}

async function toggleFont(font: V3FontRecord) {
  await runAction(async signal => {
    await v3ExtensionsApi.activateFont(font.id, font.status !== 'active', signal)
    await refreshAppearance(signal)
  }, t('admin.v3.saved'))
}

async function saveProfile() {
  if (!profileForm.id.trim()) return
  await runAction(async signal => {
    const draft = JSON.parse(profileForm.draftJson || '{}') as Record<string, unknown>
    await v3ExtensionsApi.saveCustomizationProfile({
      id: profileForm.id.trim(),
      name: profileForm.name.trim() || profileForm.id.trim(),
      draft,
    }, signal)
    await refreshAppearance(signal)
  }, t('admin.v3.saved'))
}

async function publishProfile(id: string) {
  await runAction(async signal => {
    const res = await v3ExtensionsApi.publishCustomizationProfile(id, undefined, signal)
    notice.value = `${res.id} v${res.version} (${res.sha384.slice(0, 12)})`
    await refreshAppearance(signal)
  })
}

async function runVaultSync() {
  await runAction(async signal => {
    vaultResult.value = await v3ExtensionsApi.syncVault(vaultDir.value.trim() || undefined, signal)
  }, t('admin.v3.saved'))
}

function formatBytes(bytes: number): string {
  if (bytes >= 1024 * 1024 * 1024) return `${(bytes / (1024 * 1024 * 1024)).toFixed(2)} GiB`
  if (bytes >= 1024 * 1024) return `${(bytes / (1024 * 1024)).toFixed(1)} MiB`
  if (bytes >= 1024) return `${(bytes / 1024).toFixed(1)} KiB`
  return `${bytes} B`
}

function formatUtc(iso: string): string {
  const parsed = Date.parse(iso)
  return Number.isFinite(parsed) ? getMediumShortDateTimeFormatter(siteLocale.value).format(parsed) : iso
}

watch(activeTab, tab => { void loadTab(String(tab)) })
onMounted(() => { void loadTab(String(activeTab.value)) })
</script>

<template>
  <div class="v3-ops-workspace">
    <FsusAlert v-if="error" :title="t(error)" tone="danger" :closable="false" show-icon />
    <FsusAlert v-if="notice" :title="notice" tone="success" :closable="false" show-icon />

    <FsusTabs v-model="activeTab" class="v3-tabs">
      <FsusTabPane name="cluster" :label="t('admin.v3.ops.clusterTab')">
        <div class="v3-stack">
          <FsusSettingsSection v-bind="({ 'data-fsus-density': 'compact', 'aria-labelledby': 'v3-cluster-heading' }) as HTMLAttributes">
            <header class="v3-section-header">
              <div>
                <h2 id="v3-cluster-heading">{{ t('admin.v3.ops.clusterTitle') }}</h2>
                <p>{{ t('admin.v3.ops.clusterDesc') }}</p>
              </div>
              <FsusInlineActions v-bind="({ 'data-fsus-density': 'compact' }) as HTMLAttributes">
                <FsusButton native-type="button" variant="ghost" :loading="loading" @click="refreshCurrentTab">{{ t('admin.v3.refresh') }}</FsusButton>
                <FsusButton native-type="button" variant="danger" :disabled="actionBusy" @click="toggleReadOnlyFence">
                  {{ t('admin.v3.ops.toggleReadOnly') }}
                </FsusButton>
              </FsusInlineActions>
            </header>

            <FsusSkeleton v-if="loading && !clusterStatus" :rows="3" animated />
            <template v-else-if="clusterStatus && deployStatus">
              <FsusStatusSummary
                :tone="deployStatus.readOnlyMode ? 'warning' : 'success'"
                :label="deployStatus.readOnlyMode ? 'Read-Only Fence Active' : 'Writable Release Active'"
                v-bind="({ 'data-fsus-density': 'compact' }) as HTMLAttributes"
              >
                <FsusTag size="sm" tone="info">{{ deployStatus.activeReleaseId }}</FsusTag>
                <FsusTag size="sm" tone="info">fence #{{ deployStatus.fenceEpoch }}</FsusTag>
              </FsusStatusSummary>
              <FsusKeyValueGrid v-bind="({ 'data-fsus-density': 'compact' }) as HTMLAttributes">
                <FsusKeyValueItem label="Self Node"><code>{{ clusterStatus.nodeId }}</code></FsusKeyValueItem>
                <FsusKeyValueItem label="Nodes" :value="String(clusterStatus.nodeCount)" />
                <FsusKeyValueItem label="Redis L2" :value="clusterStatus.redisEnabled ? 'Enabled' : 'Disabled'" />
                <FsusKeyValueItem label="Lease Current" :value="clusterStatus.leaseCurrent ? 'Yes' : 'No'" />
              </FsusKeyValueGrid>

              <FsusResourceList v-if="clusterNodes.length">
                <FsusResourceListItem v-for="node in clusterNodes" :key="node.nodeId">
                  <div class="v3-row">
                    <div class="v3-row-main">
                      <strong>{{ node.nodeId }}</strong>
                      <div class="v3-meta">
                        <FsusTag size="sm" :tone="node.status === 'healthy' ? 'success' : 'warning'">{{ node.status }}</FsusTag>
                        <span>{{ node.hostname }}</span>
                        <span>{{ node.activeRelease }}</span>
                        <time :datetime="node.lastHeartbeatUtc">{{ formatUtc(node.lastHeartbeatUtc) }}</time>
                      </div>
                    </div>
                    <FsusButton native-type="button" variant="ghost" :disabled="actionBusy" @click="toggleNodeDrain(node)">
                      {{ node.status === 'draining' ? t('admin.v3.ops.undrain') : t('admin.v3.ops.drain') }}
                    </FsusButton>
                  </div>
                </FsusResourceListItem>
              </FsusResourceList>
            </template>

            <form class="v3-form" @submit.prevent="activateRelease">
              <div class="v3-field-grid">
                <div class="v3-field">
                  <label for="v3-rel-id">{{ t('admin.v3.ops.releaseId') }}</label>
                  <FsusInput id="v3-rel-id" :model-value="releaseForm.releaseId" @update:model-value="v => releaseForm.releaseId = String(v)" placeholder="v3.1.0-rc1"  v-bind="{ required: true }" />
                </div>
                <div class="v3-field">
                  <label for="v3-rel-ver">{{ t('admin.v3.ops.releaseVersion') }}</label>
                  <FsusInput id="v3-rel-ver" :model-value="releaseForm.version" @update:model-value="v => releaseForm.version = String(v)" placeholder="3.1.0" />
                </div>
                <div class="v3-field">
                  <label for="v3-rel-sha">{{ t('admin.v3.ops.gitSha') }}</label>
                  <FsusInput id="v3-rel-sha" :model-value="releaseForm.gitSha" @update:model-value="v => releaseForm.gitSha = String(v)" placeholder="abc1234" />
                </div>
              </div>
              <FsusInlineActions v-bind="({ 'data-fsus-density': 'compact' }) as HTMLAttributes">
                <FsusButton native-type="submit" variant="primary" :loading="actionBusy">{{ t('admin.v3.ops.activateRelease') }}</FsusButton>
                <FsusButton native-type="button" :disabled="actionBusy" @click="drainCurrentRelease">{{ t('admin.v3.ops.drainRelease') }}</FsusButton>
              </FsusInlineActions>
            </form>
          </FsusSettingsSection>
        </div>
      </FsusTabPane>

      <FsusTabPane name="runtime" :label="t('admin.v3.ops.runtimeTab')">
        <div class="v3-stack">
          <FsusSettingsSection v-bind="({ 'data-fsus-density': 'compact', 'aria-labelledby': 'v3-cache-heading' }) as HTMLAttributes">
            <h2 id="v3-cache-heading" class="v3-subheading">{{ t('admin.v3.ops.cacheTitle') }}</h2>
            <FsusKeyValueGrid v-if="cacheDiag" v-bind="({ 'data-fsus-density': 'compact' }) as HTMLAttributes">
              <FsusKeyValueItem label="Snapshot Gen" :value="String(cacheDiag.snapshotGeneration)" />
              <FsusKeyValueItem label="Published / Prewarmed" :value="`${cacheDiag.publishedArticles} / ${cacheDiag.prewarmedArticles}`" />
              <FsusKeyValueItem label="L1 Entries / Hits" :value="`${cacheDiag.l1Entries} / ${cacheDiag.l1Hits}`" />
              <FsusKeyValueItem label="L2 Hits / Misses" :value="`${cacheDiag.l2Hits} / ${cacheDiag.misses}`" />
              <FsusKeyValueItem label="Available RAM" :value="formatBytes(cacheDiag.availableMemoryBytes)" />
            </FsusKeyValueGrid>
            <div class="v3-field v3-narrow">
              <label for="v3-evict-key">{{ t('admin.v3.ops.cacheEvictKey') }}</label>
              <FsusInput id="v3-evict-key" :model-value="evictKey" @update:model-value="v => evictKey = String(v)" placeholder="article:1" />
            </div>
            <FsusInlineActions v-bind="({ 'data-fsus-density': 'compact' }) as HTMLAttributes">
              <FsusButton native-type="button" variant="primary" :disabled="actionBusy" @click="runCacheAction('warm')">{{ t('admin.v3.ops.cacheWarm') }}</FsusButton>
              <FsusButton native-type="button" :disabled="actionBusy" @click="runCacheAction('clear')">{{ t('admin.v3.ops.cacheClear') }}</FsusButton>
              <FsusButton native-type="button" variant="ghost" :disabled="actionBusy || !evictKey.trim()" @click="runCacheAction('evict')">{{ t('admin.v3.ops.cacheEvictKey') }}</FsusButton>
            </FsusInlineActions>
          </FsusSettingsSection>

          <FsusSettingsSection v-bind="({ 'data-fsus-density': 'compact', 'aria-labelledby': 'v3-health-heading' }) as HTMLAttributes">
            <header class="v3-section-header">
              <h2 id="v3-health-heading">{{ t('admin.v3.ops.healthTitle') }}</h2>
              <FsusButton native-type="button" :loading="actionBusy" @click="runIntegrityFix">{{ t('admin.v3.ops.runIntegrityFix') }}</FsusButton>
            </header>
            <FsusKeyValueGrid v-if="opsHealth && backupSummary && integrity" v-bind="({ 'data-fsus-density': 'compact' }) as HTMLAttributes">
              <FsusKeyValueItem label="DB Latency" :value="`${opsHealth.dbLatencyMs.toFixed(2)} ms`" />
              <FsusKeyValueItem label="Database Size" :value="`${formatBytes(backupSummary.databaseSizeBytes)} (${backupSummary.tableCount} tables)`" />
              <FsusKeyValueItem label="Expired Challenges / PoW" :value="`${integrity.expiredSecurityChallenges} / ${integrity.expiredScopedPow}`" />
              <FsusKeyValueItem label="Expired Sessions / Stale Nodes" :value="`${integrity.expiredReaderSessions} / ${integrity.staleClusterNodes}`" />
              <FsusKeyValueItem label="OTLP Exports" :value="`${opsHealth.otlpEnabled ? 'On' : 'Off'} (${opsHealth.otlpExportsOk})`" />
              <FsusKeyValueItem v-if="dangerousPolicy" label="Break-Glass" :value="dangerousPolicy.offlineBreakGlassCliOnly ? 'Offline CLI Only' : 'Open'" />
            </FsusKeyValueGrid>
            <FsusCopyableDetail v-if="backupSummary" label="Offline Backup CLI" :value="backupSummary.cliBackupCommand" />
          </FsusSettingsSection>

          <FsusSettingsSection v-if="analytics" v-bind="({ 'data-fsus-density': 'compact', 'aria-labelledby': 'v3-analytics-heading' }) as HTMLAttributes">
            <h2 id="v3-analytics-heading" class="v3-subheading">{{ t('admin.v3.ops.analyticsTitle') }}</h2>
            <FsusKeyValueGrid v-bind="({ 'data-fsus-density': 'compact' }) as HTMLAttributes">
              <FsusKeyValueItem label="Total Reads" :value="String(analytics.totalReads)" />
              <FsusKeyValueItem label="Site Traffic Views" :value="String(analytics.siteTrafficViews)" />
              <FsusKeyValueItem label="RUM Beacons" :value="String(analytics.rum.beacons)" />
              <FsusKeyValueItem label="Avg LCP / TTFB" :value="`${analytics.rum.avgLcpMs.toFixed(0)} ms / ${analytics.rum.avgTtfbMs.toFixed(0)} ms`" />
              <FsusKeyValueItem label="Avg INP / CLS" :value="`${analytics.rum.avgInpMs.toFixed(0)} ms / ${analytics.rum.avgCls.toFixed(3)}`" />
            </FsusKeyValueGrid>
            <FsusResourceList v-if="analytics.topArticles.length">
              <FsusResourceListItem v-for="art in analytics.topArticles" :key="art.articleId">
                <div class="v3-row">
                  <span>#{{ art.articleId }} · {{ art.title }}</span>
                  <FsusTag size="sm" tone="info">{{ art.reads }} reads</FsusTag>
                </div>
              </FsusResourceListItem>
            </FsusResourceList>
          </FsusSettingsSection>
        </div>
      </FsusTabPane>

      <FsusTabPane name="plugins" :label="t('admin.v3.ops.pluginsTab')">
        <div class="v3-stack">
          <FsusSettingsSection v-bind="({ 'data-fsus-density': 'compact', 'aria-labelledby': 'v3-plugins-heading' }) as HTMLAttributes">
            <header class="v3-section-header">
              <div>
                <h2 id="v3-plugins-heading">{{ t('admin.v3.ops.pluginsTitle') }}</h2>
                <p>{{ t('admin.v3.ops.pluginsDesc') }}</p>
              </div>
              <FsusButton native-type="button" variant="ghost" :loading="loading" @click="refreshCurrentTab">{{ t('admin.v3.refresh') }}</FsusButton>
            </header>

            <FsusResourceList v-if="plugins.length">
              <FsusResourceListItem v-for="pl in plugins" :key="pl.id">
                <div class="v3-row">
                  <div class="v3-row-main">
                    <strong>{{ pl.name }} (<code>{{ pl.id }}</code>)</strong>
                    <div class="v3-meta">
                      <FsusTag size="sm" tone="info">{{ pl.runtime }}</FsusTag>
                      <FsusTag size="sm" :tone="pl.quarantined ? 'danger' : (pl.status === 'enabled' ? 'success' : 'neutral')">{{ pl.status }}</FsusTag>
                      <span>v{{ pl.version }}</span>
                      <span>errors: {{ pl.errorCount }}</span>
                    </div>
                  </div>
                  <FsusInlineActions v-bind="({ 'data-fsus-density': 'compact' }) as HTMLAttributes">
                    <FsusButton native-type="button" variant="ghost" @click="runPluginAction(pl.id, pl.status === 'enabled' ? 'disable' : 'enable')">
                      {{ pl.status === 'enabled' ? t('admin.v3.disable') : t('admin.v3.enable') }}
                    </FsusButton>
                    <FsusButton native-type="button" variant="ghost" @click="runPluginAction(pl.id, pl.quarantined ? 'release' : 'quarantine')">
                      {{ pl.quarantined ? t('admin.v3.ops.release') : t('admin.v3.ops.quarantine') }}
                    </FsusButton>
                    <FsusButton native-type="button" variant="ghost" @click="removePlugin(pl.id)">{{ t('admin.v3.delete') }}</FsusButton>
                  </FsusInlineActions>
                </div>
              </FsusResourceListItem>
            </FsusResourceList>
            <FsusEmptyState v-else :title="t('admin.v3.empty')" />

            <form class="v3-form" @submit.prevent="installPlugin">
              <div class="v3-field-grid">
                <div class="v3-field">
                  <label for="v3-pl-id">Plugin ID</label>
                  <FsusInput id="v3-pl-id" :model-value="pluginForm.id" @update:model-value="v => pluginForm.id = String(v)" placeholder="demo-lua-hook"  v-bind="{ required: true }" />
                </div>
                <div class="v3-field">
                  <label for="v3-pl-rt">Runtime</label>
                  <select id="v3-pl-rt" v-model="pluginForm.runtime" class="v3-select">
                    <option value="js">js (QuickJS)</option>
                    <option value="lua">lua (Lua 5.4)</option>
                  </select>
                </div>
                <div class="v3-field">
                  <label for="v3-pl-name">Name</label>
                  <FsusInput id="v3-pl-name" :model-value="pluginForm.name" @update:model-value="v => pluginForm.name = String(v)" />
                </div>
                <div class="v3-field">
                  <label for="v3-pl-hook">Hook</label>
                  <select id="v3-pl-hook" v-model="pluginForm.hook" class="v3-select">
                    <option v-for="h in supportedHooks" :key="h" :value="h">{{ h }}</option>
                  </select>
                </div>
              </div>
              <div class="v3-field">
                <label for="v3-pl-src">Source Code</label>
                <FsusInput id="v3-pl-src" :model-value="pluginForm.sourceCode" @update:model-value="v => pluginForm.sourceCode = String(v)" type="textarea" v-bind="{ rows: 4, required: true }" />
              </div>
              <FsusInlineActions v-bind="({ 'data-fsus-density': 'compact' }) as HTMLAttributes">
                <FsusButton native-type="submit" variant="primary" :loading="actionBusy">{{ t('admin.v3.ops.installPlugin') }}</FsusButton>
              </FsusInlineActions>
            </form>

            <form v-if="plugins.length" class="v3-form v3-divider-top" @submit.prevent="runPluginHookTest">
              <div class="v3-field-grid">
                <div class="v3-field">
                  <label for="v3-test-pl">Plugin</label>
                  <select id="v3-test-pl" v-model="testHookForm.pluginId" class="v3-select">
                    <option v-for="pl in plugins" :key="pl.id" :value="pl.id">{{ pl.id }} ({{ pl.runtime }})</option>
                  </select>
                </div>
                <div class="v3-field">
                  <label for="v3-test-hook">Hook</label>
                  <select id="v3-test-hook" v-model="testHookForm.hook" class="v3-select">
                    <option v-for="h in supportedHooks" :key="h" :value="h">{{ h }}</option>
                  </select>
                </div>
                <div class="v3-field">
                  <label for="v3-test-payload">JSON Payload</label>
                  <FsusInput id="v3-test-payload" :model-value="testHookForm.payloadJson" @update:model-value="v => testHookForm.payloadJson = String(v)" />
                </div>
              </div>
              <FsusInlineActions v-bind="({ 'data-fsus-density': 'compact' }) as HTMLAttributes">
                <FsusButton native-type="submit" :loading="actionBusy">{{ t('admin.v3.ops.testHook') }}</FsusButton>
              </FsusInlineActions>
              <FsusAlert
                v-if="hookTestResult"
                :tone="hookTestResult.ok ? 'success' : 'danger'"
                :title="`${hookTestResult.runtime} · ${hookTestResult.hook} · ok=${hookTestResult.ok} · ${hookTestResult.resultJson || hookTestResult.error}`"
                :closable="false"
                show-icon
              />
            </form>
          </FsusSettingsSection>
        </div>
      </FsusTabPane>

      <FsusTabPane name="themes" :label="t('admin.v3.ops.themesTab')">
        <div class="v3-stack">
          <FsusSettingsSection v-bind="({ 'data-fsus-density': 'compact', 'aria-labelledby': 'v3-themes-heading' }) as HTMLAttributes">
            <h2 id="v3-themes-heading" class="v3-subheading">{{ t('admin.v3.ops.themesTitle') }}</h2>
            <div class="v3-two-col">
              <form class="v3-form" @submit.prevent="registerTheme">
                <div class="v3-field">
                  <label for="v3-theme-id">Theme ID</label>
                  <FsusInput id="v3-theme-id" :model-value="themeForm.id" @update:model-value="v => themeForm.id = String(v)" placeholder="scholar-serif"  v-bind="{ required: true }" />
                </div>
                <div class="v3-field">
                  <label for="v3-theme-css">Safe CSS</label>
                  <FsusInput id="v3-theme-css" :model-value="themeForm.css" @update:model-value="v => themeForm.css = String(v)" type="textarea" v-bind="{ rows: 3 }" />
                </div>
                <FsusInlineActions v-bind="({ 'data-fsus-density': 'compact' }) as HTMLAttributes">
                  <FsusButton native-type="submit" variant="primary" :loading="actionBusy">{{ t('admin.v3.ops.registerTheme') }}</FsusButton>
                </FsusInlineActions>
                <FsusResourceList v-if="themes.length">
                  <FsusResourceListItem v-for="th in themes" :key="th.id">
                    <div class="v3-row">
                      <span><code>{{ th.id }}</code> v{{ th.version }} <FsusTag size="sm" :tone="th.status === 'active' ? 'success' : 'neutral'">{{ th.status }}</FsusTag></span>
                      <FsusButton native-type="button" variant="ghost" @click="activateTheme(th.id)">{{ t('admin.v3.ops.activateTheme') }}</FsusButton>
                    </div>
                  </FsusResourceListItem>
                </FsusResourceList>
              </form>

              <form class="v3-form" @submit.prevent="registerFont">
                <div class="v3-field">
                  <label for="v3-font-id">Font ID</label>
                  <FsusInput id="v3-font-id" :model-value="fontForm.id" @update:model-value="v => fontForm.id = String(v)" placeholder="noto-serif"  v-bind="{ required: true }" />
                </div>
                <div class="v3-field">
                  <label for="v3-font-fam">Font Family</label>
                  <FsusInput id="v3-font-fam" :model-value="fontForm.family" @update:model-value="v => fontForm.family = String(v)" placeholder="Noto Serif SC" />
                </div>
                <FsusInlineActions v-bind="({ 'data-fsus-density': 'compact' }) as HTMLAttributes">
                  <FsusButton native-type="submit" :loading="actionBusy">{{ t('admin.v3.ops.registerFont') }}</FsusButton>
                </FsusInlineActions>
                <FsusResourceList v-if="fonts.length">
                  <FsusResourceListItem v-for="fn in fonts" :key="fn.id">
                    <div class="v3-row">
                      <span><code>{{ fn.id }}</code> ({{ fn.family }}) <FsusTag size="sm" :tone="fn.status === 'active' ? 'success' : 'neutral'">{{ fn.status }}</FsusTag></span>
                      <FsusButton native-type="button" variant="ghost" @click="toggleFont(fn)">
                        {{ fn.status === 'active' ? t('admin.v3.disable') : t('admin.v3.enable') }}
                      </FsusButton>
                    </div>
                  </FsusResourceListItem>
                </FsusResourceList>
              </form>
            </div>

            <form class="v3-form v3-divider-top" @submit.prevent="saveProfile">
              <div class="v3-field-grid">
                <div class="v3-field">
                  <label for="v3-prof-id">Customization Profile ID</label>
                  <FsusInput id="v3-prof-id" :model-value="profileForm.id" @update:model-value="v => profileForm.id = String(v)"  v-bind="{ required: true }" />
                </div>
                <div class="v3-field">
                  <label for="v3-prof-name">Profile Name</label>
                  <FsusInput id="v3-prof-name" :model-value="profileForm.name" @update:model-value="v => profileForm.name = String(v)" />
                </div>
                <div class="v3-field">
                  <label for="v3-prof-json">Draft JSON</label>
                  <FsusInput id="v3-prof-json" :model-value="profileForm.draftJson" @update:model-value="v => profileForm.draftJson = String(v)" />
                </div>
              </div>
              <FsusInlineActions v-bind="({ 'data-fsus-density': 'compact' }) as HTMLAttributes">
                <FsusButton native-type="submit" :loading="actionBusy">{{ t('admin.v3.ops.saveProfile') }}</FsusButton>
              </FsusInlineActions>
              <FsusResourceList v-if="profiles.length">
                <FsusResourceListItem v-for="pr in profiles" :key="pr.id">
                  <div class="v3-row">
                    <span><strong>{{ pr.name }}</strong> (<code>{{ pr.id }}</code>, active v{{ pr.activeVersion }})</span>
                    <FsusButton native-type="button" variant="ghost" @click="publishProfile(pr.id)">{{ t('admin.v3.ops.publishProfile') }}</FsusButton>
                  </div>
                </FsusResourceListItem>
              </FsusResourceList>
            </form>
          </FsusSettingsSection>

          <FsusSettingsSection v-bind="({ 'data-fsus-density': 'compact', 'aria-labelledby': 'v3-vault-heading' }) as HTMLAttributes">
            <h2 id="v3-vault-heading" class="v3-subheading">{{ t('admin.v3.ops.vaultTitle') }}</h2>
            <form class="v3-form" @submit.prevent="runVaultSync">
              <div class="v3-field v3-narrow">
                <label for="v3-vault-dir">Vault Directory (optional override)</label>
                <FsusInput id="v3-vault-dir" :model-value="vaultDir" @update:model-value="v => vaultDir = String(v)" placeholder="FSUSBLOG_VAULT_DIR" />
              </div>
              <FsusInlineActions v-bind="({ 'data-fsus-density': 'compact' }) as HTMLAttributes">
                <FsusButton native-type="submit" variant="primary" :loading="actionBusy">{{ t('admin.v3.ops.vaultSync') }}</FsusButton>
              </FsusInlineActions>
            </form>
            <p v-if="vaultResult" class="v3-hint" role="status">
              Synced now: {{ vaultResult.syncedNow }} · Total synced: {{ vaultResult.totalSynced }}
            </p>
          </FsusSettingsSection>
        </div>
      </FsusTabPane>
    </FsusTabs>
  </div>
</template>

<style scoped>
.v3-ops-workspace, .v3-stack, .v3-form { display: grid; gap: var(--fsus-space-4); min-width: 0; }
.v3-tabs { min-width: 0; }
.v3-section-header { display: flex; flex-wrap: wrap; align-items: flex-start; justify-content: space-between; gap: var(--fsus-space-3); }
.v3-section-header h2, .v3-subheading { margin: 0; font-size: var(--fsus-typography-heading-sm-size); }
.v3-section-header p, .v3-hint { margin: var(--fsus-space-1) 0 0; color: var(--fsus-color-text-quiet); font-size: var(--fsus-typography-caption-md-size); }
.v3-field-grid { display: grid; gap: var(--fsus-space-3); grid-template-columns: repeat(auto-fit, minmax(min(100%, 13rem), 1fr)); }
.v3-two-col { display: grid; gap: var(--fsus-space-4); grid-template-columns: repeat(auto-fit, minmax(min(100%, 18rem), 1fr)); }
.v3-field { display: grid; gap: var(--fsus-space-1); min-width: 0; }
.v3-field label { font-size: var(--fsus-typography-caption-md-size); font-weight: 500; color: var(--fsus-color-text-primary); }
.v3-narrow { max-width: 24rem; }
.v3-select {
  min-block-size: 2.25rem;
  padding: 0.375rem 0.625rem;
  border: 1px solid var(--fsus-border);
  border-radius: var(--fsus-radius-control);
  background: var(--fsus-color-surface-base);
  color: var(--fsus-color-text-primary);
  font: inherit;
}
.v3-row { display: flex; flex-wrap: wrap; align-items: center; justify-content: space-between; gap: var(--fsus-space-2); width: 100%; }
.v3-row-main { display: grid; gap: var(--fsus-space-1); min-width: 0; }
.v3-meta { display: flex; flex-wrap: wrap; align-items: center; gap: var(--fsus-space-2); color: var(--fsus-color-text-quiet); font-size: var(--fsus-typography-caption-md-size); }
.v3-divider-top { padding-block-start: var(--fsus-space-4); border-block-start: 1px solid var(--fsus-border); }
</style>
