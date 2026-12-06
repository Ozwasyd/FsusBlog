<script setup lang="ts">
import type { HTMLAttributes } from 'vue'
import { computed, onMounted, reactive, ref, shallowRef, watch } from 'vue'
import {
  FsusAlert, FsusButton, FsusCopyableDetail, FsusEmptyState, FsusInlineActions, FsusInput,
  FsusKeyValueGrid, FsusKeyValueItem, FsusResourceList, FsusResourceListItem,
  FsusSettingsSection, FsusSkeleton, FsusStatusSummary, FsusSwitch, FsusTabPane, FsusTabs, FsusTag,
} from '@ozwasyd/fsusui'
import {
  solveV3PowSha256, solveV3PowSha384, v3SecurityApi,
  type V3AuditEntry, type V3AuditSummary, type V3AuditVerifyResult,
  type V3ChallengeIssueResponse, type V3ChallengeProvider,
  type V3RiskEvent, type V3SecurityOverview, type V3WafIpEntry, type V3WafOptions, type V3WafRule,
} from '../../../Contracts/v3-security'
import { siteLocale, t, type MessageKey } from '../siteLocale'
import { getMediumShortDateTimeFormatter } from '../dateFormatCache'
import { isAdminSessionLost, useAdminRequests } from './adminSessionClear'

const props = defineProps<{ sessionSignal: AbortSignal }>()
const emit = defineEmits<{ 'session-lost': [error: unknown] }>()

const activeTab = ref<string | number>('waf')
const loading = ref(false)
const actionBusy = ref(false)
const error = ref<MessageKey | ''>('')
const notice = ref('')

const overview = shallowRef<V3SecurityOverview | null>(null)
const optionsForm = reactive({
  enabled: true,
  blockSpoofedCrawlers: true,
  basePowDifficulty: '16',
  maxPowDifficulty: '22',
  riskChallengeThreshold: '60',
  riskBlockThreshold: '90',
  perceptionV2Enabled: true,
  readOnlyCircuitBreaker: false,
})
const verifiedCidrCount = ref(0)
const rules = shallowRef<readonly V3WafRule[]>([])
const allowlist = shallowRef<readonly V3WafIpEntry[]>([])
const blocklist = shallowRef<readonly V3WafIpEntry[]>([])
const riskEvents = shallowRef<readonly V3RiskEvent[]>([])

const newRule = reactive({
  name: '',
  priority: '100',
  action: 'block',
  pathPrefix: '',
  uaContains: '',
})
const ipForm = reactive({ cidr: '', reason: '' })
const simForm = reactive({ ip: '203.0.113.10', path: '/', userAgent: 'Mozilla/5.0' })
const simResult = shallowRef<{ blocked: boolean; status: number; recommendedPowDifficulty: number } | null>(null)

// 8-Provider Challenge Lab
const challengeProviders: readonly V3ChallengeProvider[] = [
  'pow_sha384',
  'pow_sha256',
  'pospace_argon2id_v1',
  'human_read_proof_v1',
  'passkey_step_up_v1',
  'admin_passkey_step_up_v1',
  'perception_localization_v2',
  'perception_micro_interaction_v2',
  'perception_character_v3',
]
const selectedProvider = ref<V3ChallengeProvider>('pow_sha384')
const challengeScope = ref('admin:test')
const challengeDifficulty = ref('12')
const currentChallenge = shallowRef<V3ChallengeIssueResponse | null>(null)
const challengeNonce = ref('')
const challengeAnswer = ref('')
const challengeDwellMs = ref('1200')
const challengeScrollRatio = ref('0.6')
const localizationPoint = reactive({ x: 0, y: 0, picked: false })
const sliderOffset = ref(0)
const sliderStartedAt = ref(0)
const challengePassToken = ref('')

// Audit Chain
const auditStream = ref('')
const auditSummary = shallowRef<V3AuditSummary | null>(null)
const auditEntries = shallowRef<readonly V3AuditEntry[]>([])
const auditVerification = shallowRef<V3AuditVerifyResult | null>(null)

const loadedTabs = new Set<string>()

const requests = useAdminRequests(() => props.sessionSignal, () => {
  loadedTabs.clear()
  overview.value = null
  rules.value = []
  allowlist.value = []
  blocklist.value = []
  riskEvents.value = []
  auditEntries.value = []
  auditSummary.value = null
  currentChallenge.value = null
})

function handleError(cause: unknown, fallbackKey: MessageKey) {
  if (isAdminSessionLost(cause)) {
    emit('session-lost', cause)
    return
  }
  error.value = fallbackKey
}

function applyOptionsToForm(opts: V3WafOptions) {
  optionsForm.enabled = opts.enabled
  optionsForm.blockSpoofedCrawlers = opts.blockSpoofedCrawlers
  optionsForm.basePowDifficulty = String(opts.basePowDifficulty)
  optionsForm.maxPowDifficulty = String(opts.maxPowDifficulty)
  optionsForm.riskChallengeThreshold = String(opts.riskChallengeThreshold)
  optionsForm.riskBlockThreshold = String(opts.riskBlockThreshold)
  optionsForm.perceptionV2Enabled = opts.perceptionV2Enabled
  optionsForm.readOnlyCircuitBreaker = opts.readOnlyCircuitBreaker
}

async function loadTab(tabName: string, force = false) {
  if (props.sessionSignal.aborted) return
  if (tabName === 'challenge') return
  if (!force && loadedTabs.has(tabName)) return
  const req = requests.start()
  loading.value = true
  error.value = ''
  try {
    if (tabName === 'waf') {
      const [ov, opts, ruleRes, allowRes, blockRes, crawlerRes, evRes] = await Promise.all([
        v3SecurityApi.overview(req.signal),
        v3SecurityApi.getOptions(req.signal),
        v3SecurityApi.listRules(req.signal),
        v3SecurityApi.listAllowlist(req.signal),
        v3SecurityApi.listBlocklist(req.signal),
        v3SecurityApi.crawlerRangesStatus(req.signal),
        v3SecurityApi.listRiskEvents(req.signal),
      ])
      if (!req.isCurrent() || req.signal.aborted) return
      overview.value = ov
      applyOptionsToForm(opts)
      rules.value = ruleRes.rules
      allowlist.value = allowRes.entries
      blocklist.value = blockRes.entries
      verifiedCidrCount.value = crawlerRes.verifiedCidrCount
      riskEvents.value = evRes.events
    } else if (tabName === 'audit') {
      const [audSum, audList] = await Promise.all([
        v3SecurityApi.auditSummary(req.signal),
        v3SecurityApi.listAudit(auditStream.value.trim() || undefined, req.signal),
      ])
      if (!req.isCurrent() || req.signal.aborted) return
      auditSummary.value = audSum
      auditEntries.value = audList.entries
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

async function refreshWafPolicy(signal: AbortSignal) {
  const [ov, opts] = await Promise.all([
    v3SecurityApi.overview(signal),
    v3SecurityApi.getOptions(signal),
  ])
  if (signal.aborted) return
  overview.value = ov
  applyOptionsToForm(opts)
}

async function refreshWafRules(signal: AbortSignal) {
  const [ov, ruleRes] = await Promise.all([
    v3SecurityApi.overview(signal),
    v3SecurityApi.listRules(signal),
  ])
  if (signal.aborted) return
  overview.value = ov
  rules.value = ruleRes.rules
}

async function refreshIpLists(signal: AbortSignal) {
  const [allowRes, blockRes] = await Promise.all([
    v3SecurityApi.listAllowlist(signal),
    v3SecurityApi.listBlocklist(signal),
  ])
  if (signal.aborted) return
  allowlist.value = allowRes.entries
  blocklist.value = blockRes.entries
}

async function saveWafOptions() {
  await runAction(async signal => {
    await v3SecurityApi.saveOptions({
      enabled: optionsForm.enabled,
      blockSpoofedCrawlers: optionsForm.blockSpoofedCrawlers,
      basePowDifficulty: Number(optionsForm.basePowDifficulty) || 16,
      maxPowDifficulty: Number(optionsForm.maxPowDifficulty) || 22,
      riskChallengeThreshold: Number(optionsForm.riskChallengeThreshold) || 60,
      riskBlockThreshold: Number(optionsForm.riskBlockThreshold) || 90,
      perceptionV2Enabled: optionsForm.perceptionV2Enabled,
      readOnlyCircuitBreaker: optionsForm.readOnlyCircuitBreaker,
    }, signal)
    await refreshWafPolicy(signal)
  }, t('admin.v3.saved'))
}

async function rollbackWafOptions() {
  await runAction(async signal => {
    await v3SecurityApi.rollbackOptions(signal)
    await refreshWafPolicy(signal)
  }, t('admin.v3.saved'))
}

async function syncCrawlers() {
  await runAction(async signal => {
    const res = await v3SecurityApi.syncCrawlerRanges(signal)
    verifiedCidrCount.value = res.count
    const crawlerRes = await v3SecurityApi.crawlerRangesStatus(signal)
    if (!signal.aborted) verifiedCidrCount.value = crawlerRes.verifiedCidrCount
  }, t('admin.v3.saved'))
}

async function resetRiskWindow() {
  await runAction(async signal => {
    await v3SecurityApi.resetRiskDimension('all', signal)
    const [ov, evRes] = await Promise.all([
      v3SecurityApi.overview(signal),
      v3SecurityApi.listRiskEvents(signal),
    ])
    if (signal.aborted) return
    overview.value = ov
    riskEvents.value = evRes.events
  }, t('admin.v3.saved'))
}

async function createWafRule() {
  if (!newRule.name.trim()) return
  const match: Record<string, unknown> = {}
  if (newRule.pathPrefix.trim()) match.pathPrefix = newRule.pathPrefix.trim()
  if (newRule.uaContains.trim()) match.uaContains = newRule.uaContains.trim()
  if (Object.keys(match).length === 0) {
    error.value = 'admin.v3.actionFailed'
    return
  }
  await runAction(async signal => {
    await v3SecurityApi.saveRule({
      name: newRule.name.trim(),
      priority: Number(newRule.priority) || 100,
      action: newRule.action,
      enabled: true,
      match,
    }, signal)
    newRule.name = ''
    newRule.pathPrefix = ''
    newRule.uaContains = ''
    await refreshWafRules(signal)
  }, t('admin.v3.saved'))
}

async function removeWafRule(id: string) {
  await runAction(async signal => {
    await v3SecurityApi.deleteRule(id, signal)
    await refreshWafRules(signal)
  }, t('admin.v3.saved'))
}

async function addIpEntry(kind: 'allow' | 'block') {
  if (!ipForm.cidr.trim()) return
  await runAction(async signal => {
    if (kind === 'allow') await v3SecurityApi.addAllowlist(ipForm.cidr.trim(), ipForm.reason.trim(), signal)
    else await v3SecurityApi.addBlocklist(ipForm.cidr.trim(), ipForm.reason.trim(), signal)
    ipForm.cidr = ''
    ipForm.reason = ''
    await refreshIpLists(signal)
  }, t('admin.v3.saved'))
}

async function removeIpEntry(kind: 'allow' | 'block', cidr: string) {
  await runAction(async signal => {
    if (kind === 'allow') await v3SecurityApi.deleteAllowlist(cidr, signal)
    else await v3SecurityApi.deleteBlocklist(cidr, signal)
    await refreshIpLists(signal)
  }, t('admin.v3.saved'))
}

async function runSimulation() {
  await runAction(async signal => {
    simResult.value = await v3SecurityApi.simulate({
      ip: simForm.ip.trim() || '203.0.113.10',
      path: simForm.path.trim() || '/',
      userAgent: simForm.userAgent.trim(),
    }, signal)
  })
}

// Challenge Lab handlers
const challengeSvgDataUrl = computed(() =>
  currentChallenge.value?.svg ? `data:image/svg+xml;utf8,${encodeURIComponent(currentChallenge.value.svg)}` : '',
)

async function issueChallenge() {
  await runAction(async signal => {
    challengePassToken.value = ''
    challengeNonce.value = ''
    challengeAnswer.value = ''
    localizationPoint.picked = false
    sliderOffset.value = 0
    sliderStartedAt.value = Date.now()
    currentChallenge.value = await v3SecurityApi.issueChallenge({
      provider: selectedProvider.value,
      scope: challengeScope.value.trim() || 'admin:test',
      difficulty: Number(challengeDifficulty.value) || 12,
    }, signal)
  })
}

function onLocalizationClick(event: MouseEvent) {
  const img = event.currentTarget as HTMLImageElement
  const rect = img.getBoundingClientRect()
  const scaleX = rect.width > 0 ? 320 / rect.width : 1
  const scaleY = rect.height > 0 ? 180 / rect.height : 1
  localizationPoint.x = Math.round((event.clientX - rect.left) * scaleX)
  localizationPoint.y = Math.round((event.clientY - rect.top) * scaleY)
  localizationPoint.picked = true
}

function playChallengeAudio() {
  const b64 = currentChallenge.value?.audioWavBase64
  if (!b64 || typeof AudioContext === 'undefined') return
  const bin = atob(b64)
  const bytes = new Uint8Array(bin.length)
  for (let i = 0; i < bin.length; i++) bytes[i] = bin.charCodeAt(i)
  const ctx = new AudioContext()
  void ctx.decodeAudioData(bytes.buffer).then(buf => {
    const src = ctx.createBufferSource()
    src.buffer = buf
    src.connect(ctx.destination)
    src.start(0)
    src.onended = () => { void ctx.close() }
  }).catch(() => { void ctx.close() })
}

async function autoSolveAndVerifyPow() {
  const ch = currentChallenge.value
  if (!ch || (ch.provider !== 'pow_sha384' && ch.provider !== 'pow_sha256')) return
  await runAction(async signal => {
    const nonce = ch.provider === 'pow_sha256'
      ? await solveV3PowSha256(ch.salt, ch.difficulty ?? 12, signal)
      : await solveV3PowSha384(ch.salt, ch.difficulty ?? 12, signal)
    challengeNonce.value = nonce
    const res = await v3SecurityApi.verifyChallenge({ challengeId: ch.challengeId, nonce }, signal)
    challengePassToken.value = res.passToken
  }, t('admin.v3.saved'))
}

async function verifyActiveChallenge() {
  const ch = currentChallenge.value
  if (!ch) return
  await runAction(async signal => {
    const payload: Record<string, unknown> = { challengeId: ch.challengeId }
    if (ch.provider === 'pow_sha384' || ch.provider === 'pow_sha256' || ch.provider === 'pospace_argon2id_v1') {
      payload.nonce = challengeNonce.value.trim()
    } else if (ch.provider === 'human_read_proof_v1') {
      payload.dwellMs = Number(challengeDwellMs.value) || 1200
      payload.scrollRatio = Number(challengeScrollRatio.value) || 0.6
    } else if (ch.provider === 'perception_localization_v2') {
      payload.x = localizationPoint.x
      payload.y = localizationPoint.y
    } else if (ch.provider === 'perception_micro_interaction_v2') {
      payload.offsetPx = Number(sliderOffset.value)
      payload.durationMs = Math.max(200, Date.now() - sliderStartedAt.value)
    } else if (ch.provider === 'perception_character_v3') {
      payload.answer = challengeAnswer.value.trim()
    }
    const res = await v3SecurityApi.verifyChallenge(payload, signal)
    challengePassToken.value = res.passToken
  }, t('admin.v3.saved'))
}

async function cancelActiveChallenge() {
  const ch = currentChallenge.value
  if (!ch) return
  await runAction(async signal => {
    await v3SecurityApi.cancelChallenge(ch.challengeId, signal)
    currentChallenge.value = null
    challengePassToken.value = ''
  })
}

async function refreshAudit() {
  await runAction(async signal => {
    const [sum, list] = await Promise.all([
      v3SecurityApi.auditSummary(signal),
      v3SecurityApi.listAudit(auditStream.value.trim() || undefined, signal),
    ])
    auditSummary.value = sum
    auditEntries.value = list.entries
  })
}

async function verifyAuditChain() {
  const seq = auditSummary.value?.latestSeq ?? 0
  if (seq <= 0) return
  await runAction(async signal => {
    auditVerification.value = await v3SecurityApi.verifyAuditChain(seq, signal)
  })
}

async function createAuditCheckpoint() {
  await runAction(async signal => {
    const res = await v3SecurityApi.createAuditCheckpoint(signal)
    notice.value = `#${res.checkpointId} (seq <= ${res.seqTo})`
    await refreshAudit()
  })
}

function formatUtc(iso: string): string {
  const parsed = Date.parse(iso)
  return Number.isFinite(parsed) ? getMediumShortDateTimeFormatter(siteLocale.value).format(parsed) : iso
}

watch(activeTab, tab => { void loadTab(String(tab)) })
onMounted(() => { void loadTab(String(activeTab.value)) })
</script>

<template>
  <div class="v3-shield-workspace">
    <FsusAlert v-if="error" :title="t(error)" tone="danger" :closable="false" show-icon />
    <FsusAlert v-if="notice" :title="notice" tone="success" :closable="false" show-icon />

    <FsusTabs v-model="activeTab" class="v3-tabs">
      <FsusTabPane name="waf" :label="t('admin.v3.shield.wafTab')">
        <div class="v3-stack">
          <FsusSettingsSection v-bind="({ 'data-fsus-density': 'compact', 'aria-labelledby': 'v3-waf-overview-heading' }) as HTMLAttributes">
            <header class="v3-section-header">
              <div>
                <h2 id="v3-waf-overview-heading">{{ t('admin.v3.shield.overviewTitle') }}</h2>
                <p>{{ t('admin.v3.shield.overviewDesc') }}</p>
              </div>
              <FsusButton variant="ghost" :loading="loading" @click="refreshCurrentTab">{{ t('admin.v3.refresh') }}</FsusButton>
            </header>
            <FsusSkeleton v-if="loading && !overview" :rows="3" animated />
            <template v-else-if="overview">
              <FsusStatusSummary
                :tone="overview.readOnlyCircuitBreaker ? 'warning' : (overview.wafEnabled ? 'success' : 'neutral')"
                :label="overview.wafEnabled ? t('admin.v3.active') : t('admin.v3.inactive')"
                v-bind="({ 'data-fsus-density': 'compact' }) as HTMLAttributes"
              >
                <FsusTag size="sm" :tone="overview.readOnlyCircuitBreaker ? 'danger' : 'info'">
                  gen #{{ overview.wafGeneration }}
                </FsusTag>
                <FsusTag size="sm" tone="info">PoW {{ overview.adaptivePowDifficulty }}b</FsusTag>
              </FsusStatusSummary>
              <FsusKeyValueGrid v-bind="({ 'data-fsus-density': 'compact' }) as HTMLAttributes">
                <FsusKeyValueItem label="Inspected" :value="String(overview.requestsInspected)" />
                <FsusKeyValueItem label="Blocked" :value="String(overview.requestsBlocked)" />
                <FsusKeyValueItem label="Challenged" :value="String(overview.requestsChallenged)" />
                <FsusKeyValueItem label="Spoofed Crawlers" :value="String(overview.crawlerSpoofsBlocked)" />
                <FsusKeyValueItem label="Active Rules" :value="String(overview.activeRules)" />
                <FsusKeyValueItem :label="t('admin.v3.shield.verifiedCidrs')" :value="String(verifiedCidrCount)" />
              </FsusKeyValueGrid>
            </template>
          </FsusSettingsSection>

          <FsusSettingsSection v-bind="({ 'data-fsus-density': 'compact', 'aria-labelledby': 'v3-waf-opts-heading' }) as HTMLAttributes">
            <h2 id="v3-waf-opts-heading" class="v3-subheading">{{ t('admin.v3.shield.optionsTitle') }}</h2>
            <form class="v3-form" @submit.prevent="saveWafOptions">
              <div class="v3-switch-grid">
                <label class="v3-switch-row">
                  <span>{{ t('admin.v3.shield.wafEnabled') }}</span>
                  <FsusSwitch v-model="optionsForm.enabled" />
                </label>
                <label class="v3-switch-row">
                  <span>{{ t('admin.v3.shield.blockSpoof') }}</span>
                  <FsusSwitch v-model="optionsForm.blockSpoofedCrawlers" />
                </label>
                <label class="v3-switch-row">
                  <span>{{ t('admin.v3.shield.perceptionV2') }}</span>
                  <FsusSwitch v-model="optionsForm.perceptionV2Enabled" />
                </label>
                <label class="v3-switch-row">
                  <span>{{ t('admin.v3.shield.readOnlyBreaker') }}</span>
                  <FsusSwitch v-model="optionsForm.readOnlyCircuitBreaker" />
                </label>
              </div>
              <div class="v3-field-grid">
                <div class="v3-field">
                  <label for="v3-base-pow">{{ t('admin.v3.shield.basePow') }}</label>
                  <FsusInput id="v3-base-pow" :model-value="optionsForm.basePowDifficulty" @update:model-value="v => optionsForm.basePowDifficulty = String(v)"  v-bind="{ inputmode: 'numeric' }" />
                </div>
                <div class="v3-field">
                  <label for="v3-max-pow">{{ t('admin.v3.shield.maxPow') }}</label>
                  <FsusInput id="v3-max-pow" :model-value="optionsForm.maxPowDifficulty" @update:model-value="v => optionsForm.maxPowDifficulty = String(v)"  v-bind="{ inputmode: 'numeric' }" />
                </div>
                <div class="v3-field">
                  <label for="v3-risk-challenge">{{ t('admin.v3.shield.riskChallenge') }}</label>
                  <FsusInput id="v3-risk-challenge" :model-value="optionsForm.riskChallengeThreshold" @update:model-value="v => optionsForm.riskChallengeThreshold = String(v)"  v-bind="{ inputmode: 'numeric' }" />
                </div>
                <div class="v3-field">
                  <label for="v3-risk-block">{{ t('admin.v3.shield.riskBlock') }}</label>
                  <FsusInput id="v3-risk-block" :model-value="optionsForm.riskBlockThreshold" @update:model-value="v => optionsForm.riskBlockThreshold = String(v)"  v-bind="{ inputmode: 'numeric' }" />
                </div>
              </div>
              <FsusInlineActions v-bind="({ 'data-fsus-density': 'compact' }) as HTMLAttributes">
                <FsusButton native-type="submit" variant="primary" :loading="actionBusy">{{ t('admin.v3.save') }}</FsusButton>
                <FsusButton native-type="button" :disabled="actionBusy" @click="rollbackWafOptions">{{ t('admin.v3.shield.rollbackOpts') }}</FsusButton>
                <FsusButton native-type="button" variant="ghost" :disabled="actionBusy" @click="syncCrawlers">{{ t('admin.v3.shield.syncCrawlers') }}</FsusButton>
                <FsusButton native-type="button" variant="ghost" :disabled="actionBusy" @click="resetRiskWindow">{{ t('admin.v3.shield.resetRisk') }}</FsusButton>
              </FsusInlineActions>
            </form>
          </FsusSettingsSection>

          <FsusSettingsSection v-bind="({ 'data-fsus-density': 'compact', 'aria-labelledby': 'v3-waf-rules-heading' }) as HTMLAttributes">
            <h2 id="v3-waf-rules-heading" class="v3-subheading">{{ t('admin.v3.shield.rulesTitle') }}</h2>
            <form class="v3-form" @submit.prevent="createWafRule">
              <div class="v3-field-grid">
                <div class="v3-field">
                  <label for="v3-rule-name">{{ t('admin.v3.shield.ruleName') }}</label>
                  <FsusInput id="v3-rule-name" :model-value="newRule.name" @update:model-value="v => newRule.name = String(v)"  v-bind="{ required: true }" />
                </div>
                <div class="v3-field">
                  <label for="v3-rule-prio">{{ t('admin.v3.shield.rulePriority') }}</label>
                  <FsusInput id="v3-rule-prio" :model-value="newRule.priority" @update:model-value="v => newRule.priority = String(v)"  v-bind="{ inputmode: 'numeric' }" />
                </div>
                <div class="v3-field">
                  <label for="v3-rule-action">{{ t('admin.v3.shield.ruleAction') }}</label>
                  <select id="v3-rule-action" v-model="newRule.action" class="v3-select">
                    <option value="block">block</option>
                    <option value="challenge">challenge</option>
                    <option value="log">log</option>
                    <option value="allow">allow</option>
                  </select>
                </div>
                <div class="v3-field">
                  <label for="v3-rule-path">{{ t('admin.v3.shield.rulePathPrefix') }}</label>
                  <FsusInput id="v3-rule-path" :model-value="newRule.pathPrefix" @update:model-value="v => newRule.pathPrefix = String(v)" placeholder="/api/..." />
                </div>
                <div class="v3-field">
                  <label for="v3-rule-ua">{{ t('admin.v3.shield.ruleUaContains') }}</label>
                  <FsusInput id="v3-rule-ua" :model-value="newRule.uaContains" @update:model-value="v => newRule.uaContains = String(v)" placeholder="Scrapy" />
                </div>
              </div>
              <FsusInlineActions v-bind="({ 'data-fsus-density': 'compact' }) as HTMLAttributes">
                <FsusButton native-type="submit" variant="primary" :loading="actionBusy">{{ t('admin.v3.shield.addRule') }}</FsusButton>
              </FsusInlineActions>
            </form>
            <FsusResourceList v-if="rules.length">
              <FsusResourceListItem v-for="rule in rules" :key="rule.id">
                <div class="v3-row">
                  <div class="v3-row-main">
                    <strong>{{ rule.name }}</strong>
                    <div class="v3-meta">
                      <FsusTag size="sm" :tone="rule.action === 'block' ? 'danger' : 'info'">{{ rule.action }}</FsusTag>
                      <span>P{{ rule.priority }}</span>
                      <span>rev {{ rule.revision }}</span>
                      <code>{{ rule.matchJson }}</code>
                    </div>
                  </div>
                  <FsusButton native-type="button" variant="ghost" :disabled="actionBusy" @click="removeWafRule(rule.id)">
                    {{ t('admin.v3.delete') }}
                  </FsusButton>
                </div>
              </FsusResourceListItem>
            </FsusResourceList>
            <FsusEmptyState v-else :title="t('admin.v3.empty')" />
          </FsusSettingsSection>

          <FsusSettingsSection v-bind="({ 'data-fsus-density': 'compact', 'aria-labelledby': 'v3-waf-ip-heading' }) as HTMLAttributes">
            <h2 id="v3-waf-ip-heading" class="v3-subheading">{{ t('admin.v3.shield.ipListsTitle') }}</h2>
            <div class="v3-field-grid">
              <div class="v3-field">
                <label for="v3-ip-cidr">{{ t('admin.v3.shield.cidr') }}</label>
                <FsusInput id="v3-ip-cidr" :model-value="ipForm.cidr" @update:model-value="v => ipForm.cidr = String(v)" placeholder="203.0.113.0/24" />
              </div>
              <div class="v3-field">
                <label for="v3-ip-reason">{{ t('admin.v3.shield.reason') }}</label>
                <FsusInput id="v3-ip-reason" :model-value="ipForm.reason" @update:model-value="v => ipForm.reason = String(v)" />
              </div>
            </div>
            <FsusInlineActions v-bind="({ 'data-fsus-density': 'compact' }) as HTMLAttributes">
              <FsusButton native-type="button" :disabled="actionBusy || !ipForm.cidr.trim()" @click="addIpEntry('allow')">{{ t('admin.v3.shield.addAllow') }}</FsusButton>
              <FsusButton native-type="button" variant="danger" :disabled="actionBusy || !ipForm.cidr.trim()" @click="addIpEntry('block')">{{ t('admin.v3.shield.addBlock') }}</FsusButton>
            </FsusInlineActions>
            <div class="v3-two-col">
              <div>
                <h3 class="v3-mini-heading">{{ t('admin.v3.shield.allowlist') }} ({{ allowlist.length }})</h3>
                <FsusResourceList v-if="allowlist.length">
                  <FsusResourceListItem v-for="entry in allowlist" :key="entry.cidr">
                    <div class="v3-row">
                      <span><code>{{ entry.cidr }}</code> <small>{{ entry.reason }}</small></span>
                      <FsusButton native-type="button" variant="ghost" @click="removeIpEntry('allow', entry.cidr)">{{ t('admin.v3.delete') }}</FsusButton>
                    </div>
                  </FsusResourceListItem>
                </FsusResourceList>
              </div>
              <div>
                <h3 class="v3-mini-heading">{{ t('admin.v3.shield.blocklist') }} ({{ blocklist.length }})</h3>
                <FsusResourceList v-if="blocklist.length">
                  <FsusResourceListItem v-for="entry in blocklist" :key="entry.cidr">
                    <div class="v3-row">
                      <span><code>{{ entry.cidr }}</code> <small>{{ entry.reason }}</small></span>
                      <FsusButton native-type="button" variant="ghost" @click="removeIpEntry('block', entry.cidr)">{{ t('admin.v3.delete') }}</FsusButton>
                    </div>
                  </FsusResourceListItem>
                </FsusResourceList>
              </div>
            </div>
          </FsusSettingsSection>

          <FsusSettingsSection v-bind="({ 'data-fsus-density': 'compact', 'aria-labelledby': 'v3-waf-sim-heading' }) as HTMLAttributes">
            <h2 id="v3-waf-sim-heading" class="v3-subheading">{{ t('admin.v3.shield.simTitle') }}</h2>
            <form class="v3-form" @submit.prevent="runSimulation">
              <div class="v3-field-grid">
                <div class="v3-field">
                  <label for="v3-sim-ip">{{ t('admin.v3.shield.simIp') }}</label>
                  <FsusInput id="v3-sim-ip" :model-value="simForm.ip" @update:model-value="v => simForm.ip = String(v)" />
                </div>
                <div class="v3-field">
                  <label for="v3-sim-path">{{ t('admin.v3.shield.simPath') }}</label>
                  <FsusInput id="v3-sim-path" :model-value="simForm.path" @update:model-value="v => simForm.path = String(v)" />
                </div>
                <div class="v3-field">
                  <label for="v3-sim-ua">{{ t('admin.v3.shield.simUa') }}</label>
                  <FsusInput id="v3-sim-ua" :model-value="simForm.userAgent" @update:model-value="v => simForm.userAgent = String(v)" />
                </div>
              </div>
              <FsusInlineActions v-bind="({ 'data-fsus-density': 'compact' }) as HTMLAttributes">
                <FsusButton native-type="submit" :loading="actionBusy">{{ t('admin.v3.shield.runSim') }}</FsusButton>
              </FsusInlineActions>
            </form>
            <FsusAlert
              v-if="simResult"
              :tone="simResult.blocked ? 'warning' : 'success'"
              :title="`HTTP ${simResult.status} · blocked=${simResult.blocked} · recommendedPoW=${simResult.recommendedPowDifficulty}b`"
              :closable="false"
              show-icon
            />
            <FsusResourceList v-if="riskEvents.length">
              <FsusResourceListItem v-for="ev in riskEvents.slice(0, 12)" :key="ev.id">
                <div class="v3-row">
                  <div class="v3-row-main">
                    <code>{{ ev.ip }}</code> · <span>{{ ev.path }}</span>
                    <div class="v3-meta">
                      <FsusTag size="sm" :tone="ev.action === 'block' ? 'danger' : 'warning'">{{ ev.action }}</FsusTag>
                      <span v-if="ev.ruleId">{{ ev.ruleId }}</span>
                      <span>score {{ ev.score }}</span>
                      <time :datetime="ev.occurredAtUtc">{{ formatUtc(ev.occurredAtUtc) }}</time>
                    </div>
                  </div>
                </div>
              </FsusResourceListItem>
            </FsusResourceList>
          </FsusSettingsSection>
        </div>
      </FsusTabPane>

      <FsusTabPane name="challenge" :label="t('admin.v3.shield.challengeTab')">
        <FsusSettingsSection v-bind="({ 'data-fsus-density': 'compact', 'aria-labelledby': 'v3-challenge-heading' }) as HTMLAttributes">
          <header class="v3-section-header">
            <div>
              <h2 id="v3-challenge-heading">{{ t('admin.v3.shield.challengeTitle') }}</h2>
              <p>{{ t('admin.v3.shield.challengeDesc') }}</p>
            </div>
          </header>
          <form class="v3-form" @submit.prevent="issueChallenge">
            <div class="v3-field-grid">
              <div class="v3-field">
                <label for="v3-chal-provider">{{ t('admin.v3.shield.provider') }}</label>
                <select id="v3-chal-provider" v-model="selectedProvider" class="v3-select">
                  <option v-for="p in challengeProviders" :key="p" :value="p">{{ p }}</option>
                </select>
              </div>
              <div class="v3-field">
                <label for="v3-chal-scope">{{ t('admin.v3.shield.scope') }}</label>
                <FsusInput id="v3-chal-scope" :model-value="challengeScope" @update:model-value="v => challengeScope = String(v)" />
              </div>
              <div class="v3-field">
                <label for="v3-chal-diff">Difficulty (bits)</label>
                <FsusInput id="v3-chal-diff" :model-value="challengeDifficulty" @update:model-value="v => challengeDifficulty = String(v)"  v-bind="{ inputmode: 'numeric' }" />
              </div>
            </div>
            <FsusInlineActions v-bind="({ 'data-fsus-density': 'compact' }) as HTMLAttributes">
              <FsusButton native-type="submit" variant="primary" :loading="actionBusy">{{ t('admin.v3.shield.issueChallenge') }}</FsusButton>
              <FsusButton v-if="currentChallenge" native-type="button" variant="ghost" :disabled="actionBusy" @click="cancelActiveChallenge">
                {{ t('admin.v3.shield.cancelChallenge') }}
              </FsusButton>
            </FsusInlineActions>
          </form>

          <div v-if="currentChallenge" class="v3-challenge-box">
            <FsusKeyValueGrid v-bind="({ 'data-fsus-density': 'compact' }) as HTMLAttributes">
              <FsusKeyValueItem label="ID"><code>{{ currentChallenge.challengeId }}</code></FsusKeyValueItem>
              <FsusKeyValueItem label="Provider"><code>{{ currentChallenge.provider }}</code></FsusKeyValueItem>
              <FsusKeyValueItem label="Salt"><code>{{ currentChallenge.salt }}</code></FsusKeyValueItem>
            </FsusKeyValueGrid>

            <div v-if="currentChallenge.provider === 'pow_sha384' || currentChallenge.provider === 'pow_sha256' || currentChallenge.provider === 'pospace_argon2id_v1'" class="v3-form">
              <div class="v3-field">
                <label for="v3-chal-nonce">Nonce</label>
                <FsusInput id="v3-chal-nonce" :model-value="challengeNonce" @update:model-value="v => challengeNonce = String(v)" />
              </div>
              <FsusInlineActions v-bind="({ 'data-fsus-density': 'compact' }) as HTMLAttributes">
                <FsusButton v-if="currentChallenge.provider === 'pow_sha384' || currentChallenge.provider === 'pow_sha256'" native-type="button" variant="primary" :loading="actionBusy" @click="autoSolveAndVerifyPow">
                  {{ t('admin.v3.shield.autoSolvePow') }}
                </FsusButton>
                <FsusButton native-type="button" :loading="actionBusy" @click="verifyActiveChallenge">
                  {{ t('admin.v3.shield.verifyChallenge') }}
                </FsusButton>
              </FsusInlineActions>
            </div>

            <div v-else-if="currentChallenge.provider === 'human_read_proof_v1'" class="v3-form">
              <div class="v3-field-grid">
                <div class="v3-field">
                  <label for="v3-chal-dwell">Dwell (ms, min {{ currentChallenge.minDwellMs ?? 800 }})</label>
                  <FsusInput id="v3-chal-dwell" :model-value="challengeDwellMs" @update:model-value="v => challengeDwellMs = String(v)"  v-bind="{ inputmode: 'numeric' }" />
                </div>
                <div class="v3-field">
                  <label for="v3-chal-scroll">Scroll ratio (min {{ currentChallenge.minScrollRatio ?? 0.25 }})</label>
                  <FsusInput id="v3-chal-scroll" :model-value="challengeScrollRatio" @update:model-value="v => challengeScrollRatio = String(v)" />
                </div>
              </div>
              <FsusInlineActions v-bind="({ 'data-fsus-density': 'compact' }) as HTMLAttributes">
                <FsusButton native-type="button" variant="primary" :loading="actionBusy" @click="verifyActiveChallenge">
                  {{ t('admin.v3.shield.verifyChallenge') }}
                </FsusButton>
              </FsusInlineActions>
            </div>

            <div v-else-if="currentChallenge.provider === 'perception_localization_v2'" class="v3-form">
              <img
                v-if="challengeSvgDataUrl"
                :src="challengeSvgDataUrl"
                alt="Click the target circle in the localization challenge"
                class="v3-challenge-img"
                width="320"
                height="180"
                @click="onLocalizationClick"
              >
              <p class="v3-hint" role="status">
                {{ localizationPoint.picked ? `Selected (${localizationPoint.x}, ${localizationPoint.y})` : 'Click target on image above' }}
              </p>
              <FsusInlineActions v-bind="({ 'data-fsus-density': 'compact' }) as HTMLAttributes">
                <FsusButton native-type="button" variant="primary" :disabled="!localizationPoint.picked" :loading="actionBusy" @click="verifyActiveChallenge">
                  {{ t('admin.v3.shield.verifyChallenge') }}
                </FsusButton>
              </FsusInlineActions>
            </div>

            <div v-else-if="currentChallenge.provider === 'perception_micro_interaction_v2'" class="v3-form">
              <label for="v3-chal-slider">
                Target offset: {{ currentChallenge.targetOffsetPx }}px (±{{ currentChallenge.tolerancePx ?? 12 }}px) · Current: {{ sliderOffset }}px
              </label>
              <input
                id="v3-chal-slider"
                v-model.number="sliderOffset"
                type="range"
                min="0"
                :max="currentChallenge.trackWidth ?? 280"
                class="v3-range"
              >
              <FsusInlineActions v-bind="({ 'data-fsus-density': 'compact' }) as HTMLAttributes">
                <FsusButton native-type="button" variant="primary" :loading="actionBusy" @click="verifyActiveChallenge">
                  {{ t('admin.v3.shield.verifyChallenge') }}
                </FsusButton>
              </FsusInlineActions>
            </div>

            <div v-else-if="currentChallenge.provider === 'perception_character_v3'" class="v3-form">
              <img
                v-if="challengeSvgDataUrl"
                :src="challengeSvgDataUrl"
                alt="Character verification image"
                class="v3-challenge-img"
                width="260"
                height="90"
              >
              <FsusInlineActions v-bind="({ 'data-fsus-density': 'compact' }) as HTMLAttributes">
                <FsusButton v-if="currentChallenge.audioWavBase64" native-type="button" variant="ghost" @click="playChallengeAudio">
                  Play WAV Audio
                </FsusButton>
              </FsusInlineActions>
              <div class="v3-field">
                <label for="v3-chal-char">Characters</label>
                <FsusInput id="v3-chal-char" :model-value="challengeAnswer" @update:model-value="v => challengeAnswer = String(v)"  v-bind="{ autocorrect: 'off', autocapitalize: 'none', spellcheck: 'false' }" />
              </div>
              <FsusInlineActions v-bind="({ 'data-fsus-density': 'compact' }) as HTMLAttributes">
                <FsusButton native-type="button" variant="primary" :loading="actionBusy" @click="verifyActiveChallenge">
                  {{ t('admin.v3.shield.verifyChallenge') }}
                </FsusButton>
              </FsusInlineActions>
            </div>

            <div v-else class="v3-form">
              <FsusInlineActions v-bind="({ 'data-fsus-density': 'compact' }) as HTMLAttributes">
                <FsusButton native-type="button" variant="primary" :loading="actionBusy" @click="verifyActiveChallenge">
                  {{ t('admin.v3.shield.verifyChallenge') }}
                </FsusButton>
              </FsusInlineActions>
            </div>

            <FsusCopyableDetail v-if="challengePassToken" label="Verified Pass Token" :value="challengePassToken" />
          </div>
        </FsusSettingsSection>
      </FsusTabPane>

      <FsusTabPane name="audit" :label="t('admin.v3.shield.auditTab')">
        <FsusSettingsSection v-bind="({ 'data-fsus-density': 'compact', 'aria-labelledby': 'v3-audit-heading' }) as HTMLAttributes">
          <header class="v3-section-header">
            <div>
              <h2 id="v3-audit-heading">{{ t('admin.v3.shield.auditTitle') }}</h2>
              <p>{{ t('admin.v3.shield.auditDesc') }}</p>
            </div>
            <FsusInlineActions v-bind="({ 'data-fsus-density': 'compact' }) as HTMLAttributes">
              <FsusButton native-type="button" variant="ghost" :loading="actionBusy" @click="refreshAudit">{{ t('admin.v3.refresh') }}</FsusButton>
              <FsusButton native-type="button" :disabled="actionBusy || !auditSummary?.latestSeq" @click="verifyAuditChain">
                {{ t('admin.v3.shield.verifyChain') }}
              </FsusButton>
              <FsusButton native-type="button" variant="primary" :disabled="actionBusy || !auditSummary?.latestSeq" @click="createAuditCheckpoint">
                {{ t('admin.v3.shield.createCheckpoint') }}
              </FsusButton>
            </FsusInlineActions>
          </header>

          <FsusKeyValueGrid v-if="auditSummary" v-bind="({ 'data-fsus-density': 'compact' }) as HTMLAttributes">
            <FsusKeyValueItem label="Total Entries" :value="String(auditSummary.totalEntries)" />
            <FsusKeyValueItem label="Latest Seq" :value="String(auditSummary.latestSeq)" />
            <FsusKeyValueItem label="Latest Checkpoint" :value="String(auditSummary.latestCheckpointId)" />
            <FsusKeyValueItem label="Tip SHA-384"><code>{{ auditSummary.tipSha384.slice(0, 20) || '—' }}</code></FsusKeyValueItem>
          </FsusKeyValueGrid>

          <FsusAlert
            v-if="auditVerification"
            :tone="auditVerification.verified ? 'success' : 'danger'"
            :title="`verified=${auditVerification.verified} · chain=${auditVerification.chainValid} · hmac=${auditVerification.hmacValid} · checked=${auditVerification.checkedCount}`"
            :closable="false"
            show-icon
          />

          <div class="v3-field v3-narrow">
            <label for="v3-audit-stream">{{ t('admin.v3.shield.streamFilter') }}</label>
            <select id="v3-audit-stream" v-model="auditStream" class="v3-select" @change="refreshAudit">
              <option value="">all</option>
              <option value="admin">admin</option>
              <option value="security">security</option>
            </select>
          </div>

          <FsusResourceList v-if="auditEntries.length">
            <FsusResourceListItem v-for="item in auditEntries.slice(0, 25)" :key="item.seq">
              <div class="v3-row">
                <div class="v3-row-main">
                  <strong>#{{ item.seq }} · {{ item.action }}</strong>
                  <div class="v3-meta">
                    <FsusTag size="sm" tone="info">{{ item.stream }}</FsusTag>
                    <span>{{ item.actorId }}</span>
                    <span>{{ item.targetType }}:{{ item.targetId }}</span>
                    <code>{{ item.entrySha384.slice(0, 12) }}</code>
                    <time :datetime="item.occurredAtUtc">{{ formatUtc(item.occurredAtUtc) }}</time>
                  </div>
                </div>
              </div>
            </FsusResourceListItem>
          </FsusResourceList>
          <FsusEmptyState v-else :title="t('admin.v3.empty')" />
        </FsusSettingsSection>
      </FsusTabPane>
    </FsusTabs>
  </div>
</template>

<style scoped>
.v3-shield-workspace, .v3-stack, .v3-form { display: grid; gap: var(--fsus-space-4); min-width: 0; }
.v3-tabs { min-width: 0; }
.v3-section-header { display: flex; flex-wrap: wrap; align-items: flex-start; justify-content: space-between; gap: var(--fsus-space-3); }
.v3-section-header h2, .v3-subheading { margin: 0; font-size: var(--fsus-typography-heading-sm-size); }
.v3-section-header p, .v3-hint { margin: var(--fsus-space-1) 0 0; color: var(--fsus-color-text-quiet); font-size: var(--fsus-typography-caption-md-size); }
.v3-mini-heading { margin: 0 0 var(--fsus-space-2); font-size: var(--fsus-typography-body-md-size); font-weight: 600; }
.v3-switch-grid { display: grid; gap: var(--fsus-space-3); grid-template-columns: repeat(auto-fit, minmax(min(100%, 15rem), 1fr)); }
.v3-switch-row { display: flex; align-items: center; justify-content: space-between; gap: var(--fsus-space-2); font-size: var(--fsus-typography-body-md-size); }
.v3-field-grid { display: grid; gap: var(--fsus-space-3); grid-template-columns: repeat(auto-fit, minmax(min(100%, 13rem), 1fr)); }
.v3-two-col { display: grid; gap: var(--fsus-space-4); grid-template-columns: repeat(auto-fit, minmax(min(100%, 18rem), 1fr)); }
.v3-field { display: grid; gap: var(--fsus-space-1); min-width: 0; }
.v3-field label { font-size: var(--fsus-typography-caption-md-size); font-weight: 500; color: var(--fsus-color-text-primary); }
.v3-narrow { max-width: 16rem; }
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
.v3-meta code { word-break: break-all; }
.v3-challenge-box { display: grid; gap: var(--fsus-space-4); padding-block-start: var(--fsus-space-4); border-block-start: 1px solid var(--fsus-border); }
.v3-challenge-img { display: block; max-width: 100%; height: auto; border: 1px solid var(--fsus-border); border-radius: var(--fsus-radius-control); cursor: crosshair; }
.v3-range { width: min(100%, 20rem); accent-color: var(--fsus-scholarly-blue); }
</style>
