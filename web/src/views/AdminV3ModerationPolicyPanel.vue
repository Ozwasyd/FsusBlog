<script setup lang="ts">
import type { HTMLAttributes } from 'vue'
import { onMounted, reactive, ref, shallowRef } from 'vue'
import {
  FsusAlert, FsusButton, FsusEmptyState, FsusInlineActions, FsusInput,
  FsusKeyValueGrid, FsusKeyValueItem, FsusResourceList, FsusResourceListItem,
  FsusSelect, FsusSettingsSection, FsusSkeleton, FsusSwitch, FsusTag,
} from '@ozwasyd/fsusui'
import {
  v3ModerationApi,
  type V3AntiSpamModelStatus, type V3FilterDictionary, type V3ModerationOverview,
  type V3RegionLegalPolicy, type V3ReplayPreviewResult,
} from '../../contracts/v3-moderation'
import { t, type MessageKey } from '../siteLocale'
import { isAdminSessionLost, useAdminRequests } from './adminSessionClear'

const props = defineProps<{ sessionSignal: AbortSignal }>()
const emit = defineEmits<{ 'session-lost': [error: unknown] }>()

const loading = ref(false)
const actionBusy = ref(false)
const error = ref<MessageKey | ''>('')
const notice = ref('')

const overview = shallowRef<V3ModerationOverview | null>(null)
const globalState = reactive({
  globalCommentsEnabled: true,
  globalAnonymousEnabled: true,
  globalPreModeration: true,
})
const dictionaries = shallowRef<readonly V3FilterDictionary[]>([])
const dictForm = reactive({ id: '', kind: 'sensitive' as 'sensitive' | 'ad', name: '', content: '', note: '' })

const modelStatus = shallowRef<V3AntiSpamModelStatus | null>(null)
const modelForm = reactive({ id: 'antispam-v1', version: '1', threshold: '0.75', weightsJson: '{"spam":2.0,"free":1.2}' })
const replayForm = reactive({ text: '', regionCode: 'GLOBAL', anonymous: false })
const replayResult = shallowRef<V3ReplayPreviewResult | null>(null)

const regionPolicies = shallowRef<readonly V3RegionLegalPolicy[]>([])
const regionForm = reactive({
  regionCode: 'CN',
  commentMode: 'moderated',
  requirePreModeration: true,
  allowAnonymous: false,
  autoBlockKeywords: true,
})
const effectivePreview = shallowRef<V3RegionLegalPolicy | null>(null)

const articlePolicyForm = reactive({
  articleId: '',
  commentMode: 'open',
  allowAnonymous: true,
  requirePreModeration: true,
  maxDepth: '32',
})
const threadPolicyForm = reactive({
  articleId: '',
  rootId: '',
  locked: false,
  slowModeSeconds: '0',
  reason: '',
})

const requests = useAdminRequests(() => props.sessionSignal, () => {
  overview.value = null
  dictionaries.value = []
  modelStatus.value = null
  regionPolicies.value = []
})

function handleError(cause: unknown, fallbackKey: MessageKey) {
  if (isAdminSessionLost(cause)) {
    emit('session-lost', cause)
    return
  }
  error.value = fallbackKey
}

async function loadAll() {
  if (props.sessionSignal.aborted) return
  const req = requests.start()
  loading.value = true
  error.value = ''
  try {
    const [ov, rt, dictRes, modRes, polRes] = await Promise.all([
      v3ModerationApi.overview(req.signal),
      v3ModerationApi.runtimeStatus(req.signal),
      v3ModerationApi.listDictionaries(req.signal),
      v3ModerationApi.modelStatus(req.signal),
      v3ModerationApi.listRegionPolicies(req.signal),
    ])
    if (!req.isCurrent() || req.signal.aborted) return
    overview.value = ov
    globalState.globalCommentsEnabled = rt.globalCommentsEnabled
    globalState.globalAnonymousEnabled = rt.globalAnonymousEnabled
    globalState.globalPreModeration = rt.globalPreModeration
    dictionaries.value = dictRes.dictionaries
    modelStatus.value = modRes
    modelForm.id = modRes.modelId || 'antispam-v1'
    modelForm.threshold = String(modRes.threshold)
    regionPolicies.value = polRes.policies
  } catch (cause) {
    if (!req.signal.aborted) handleError(cause, 'admin.v3.loadFailed')
  } finally {
    if (req.finish()) loading.value = false
  }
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

type GlobalModerationKey = keyof typeof globalState

async function toggleGlobalState(key: GlobalModerationKey, next: boolean) {
  if (actionBusy.value || loading.value || props.sessionSignal.aborted) return
  const previous = globalState[key]
  if (previous === next) return
  const signal = requests.signal()
  actionBusy.value = true
  error.value = ''
  notice.value = ''
  globalState[key] = next
  try {
    const res = await v3ModerationApi.updateGlobalState({ ...globalState }, signal)
    if (signal.aborted) return
    if (overview.value && typeof res.generation === 'number') {
      overview.value = { ...overview.value, generation: res.generation }
    }
    notice.value = t('admin.v3.saved')
  } catch (cause) {
    if (!signal.aborted) {
      globalState[key] = previous
      handleError(cause, 'admin.v3.actionFailed')
    }
  } finally {
    actionBusy.value = false
  }
}

async function saveAndReloadDictionary() {
  if (!dictForm.id.trim() || !dictForm.content.trim()) return
  await runAction(async signal => {
    await v3ModerationApi.reloadDictionary({
      id: dictForm.id.trim(),
      kind: dictForm.kind,
      name: dictForm.name.trim() || dictForm.id.trim(),
      content: dictForm.content,
      note: dictForm.note.trim(),
    }, signal)
    dictForm.content = ''
    dictForm.note = ''
    await loadAll()
  }, t('admin.v3.saved'))
}

async function toggleDictionary(dict: V3FilterDictionary) {
  await runAction(async signal => {
    await v3ModerationApi.toggleDictionary(dict.id, !dict.enabled, signal)
    await loadAll()
  }, t('admin.v3.saved'))
}

async function rollbackDictionary(dict: V3FilterDictionary) {
  if (dict.currentVersion <= 1) return
  await runAction(async signal => {
    await v3ModerationApi.rollbackDictionary(dict.id, dict.currentVersion - 1, signal)
    await loadAll()
  }, t('admin.v3.saved'))
}

async function reloadAntiSpamModel() {
  await runAction(async signal => {
    const weights = JSON.parse(modelForm.weightsJson || '{}') as Record<string, unknown>
    await v3ModerationApi.reloadModel({
      id: modelForm.id.trim() || 'antispam-v1',
      version: Number(modelForm.version) || 1,
      threshold: Number(modelForm.threshold) || 0.75,
      weights,
    }, signal)
    await loadAll()
  }, t('admin.v3.saved'))
}

async function runReplay() {
  if (!replayForm.text.trim()) return
  await runAction(async signal => {
    replayResult.value = await v3ModerationApi.replayPreview({
      text: replayForm.text,
      regionCode: replayForm.regionCode.trim() || 'GLOBAL',
      anonymous: replayForm.anonymous,
    }, signal)
  })
}

async function saveRegionPolicy() {
  if (!regionForm.regionCode.trim()) return
  await runAction(async signal => {
    await v3ModerationApi.upsertRegionPolicy({
      regionCode: regionForm.regionCode.trim().toUpperCase(),
      commentMode: regionForm.commentMode,
      requirePreModeration: regionForm.requirePreModeration,
      allowAnonymous: regionForm.allowAnonymous,
      autoBlockKeywords: regionForm.autoBlockKeywords,
    }, signal)
    await loadAll()
  }, t('admin.v3.saved'))
}

async function previewRegionEffective() {
  if (!regionForm.regionCode.trim()) return
  await runAction(async signal => {
    effectivePreview.value = await v3ModerationApi.previewEffectivePolicy(regionForm.regionCode.trim().toUpperCase(), signal)
  })
}

async function loadArticlePolicy() {
  const aid = Number(articlePolicyForm.articleId)
  if (!Number.isInteger(aid) || aid <= 0) return
  await runAction(async signal => {
    const res = await v3ModerationApi.getArticlePolicy(aid, signal)
    articlePolicyForm.commentMode = res.commentMode
    articlePolicyForm.allowAnonymous = res.allowAnonymous
    articlePolicyForm.requirePreModeration = res.requirePreModeration
    articlePolicyForm.maxDepth = String(res.maxDepth)
  })
}

async function saveArticlePolicy() {
  const aid = Number(articlePolicyForm.articleId)
  if (!Number.isInteger(aid) || aid <= 0) return
  await runAction(async signal => {
    await v3ModerationApi.saveArticlePolicy({
      articleId: aid,
      commentMode: articlePolicyForm.commentMode,
      allowAnonymous: articlePolicyForm.allowAnonymous,
      requirePreModeration: articlePolicyForm.requirePreModeration,
      maxDepth: Number(articlePolicyForm.maxDepth) || 32,
    }, signal)
  }, t('admin.v3.saved'))
}

async function saveThreadPolicy() {
  const aid = Number(threadPolicyForm.articleId)
  if (!Number.isInteger(aid) || aid <= 0 || !threadPolicyForm.rootId.trim()) return
  await runAction(async signal => {
    await v3ModerationApi.updateThreadPolicy(aid, threadPolicyForm.rootId.trim(), {
      locked: threadPolicyForm.locked,
      slowModeSeconds: Number(threadPolicyForm.slowModeSeconds) || 0,
      reason: threadPolicyForm.reason.trim(),
    }, signal)
  }, t('admin.v3.saved'))
}

const dictKindOptions = [
  { value: 'sensitive', label: 'sensitive' },
  { value: 'ad', label: 'ad' },
] as const
const regionCommentModeOptions = [
  { value: 'open', label: 'open' },
  { value: 'moderated', label: 'moderated' },
  { value: 'disabled', label: 'disabled' },
] as const
const articleCommentModeOptions = [
  { value: 'open', label: 'open' },
  { value: 'moderated', label: 'moderated' },
  { value: 'closed', label: 'closed' },
] as const

onMounted(() => { void loadAll() })
</script>

<template>
  <div class="v3-mod-panel">
    <FsusAlert v-if="error" :title="t(error)" tone="danger" :closable="false" show-icon />
    <FsusAlert v-if="notice" :title="notice" tone="success" :closable="false" show-icon />
    <FsusSkeleton v-if="loading && !overview" :rows="3" animated />

    <FsusSettingsSection :title="t('admin.v3.mod.runtimeTitle')" v-bind="({ 'data-fsus-density': 'compact' }) as HTMLAttributes">
      <template #actions>
        <FsusButton native-type="button" variant="ghost" :loading="loading" @click="loadAll">{{ t('admin.v3.refresh') }}</FsusButton>
      </template>
      <FsusKeyValueGrid v-if="overview" v-bind="({ 'data-fsus-density': 'compact' }) as HTMLAttributes">
        <FsusKeyValueItem label="Filter Gen" :value="String(overview.generation)" />
        <FsusKeyValueItem label="Dictionaries" :value="String(overview.enabledDictionaries)" />
        <FsusKeyValueItem label="Sensitive / Ad Terms" :value="`${overview.sensitiveWordCount} / ${overview.adWordCount}`" />
        <FsusKeyValueItem label="Region Policies" :value="String(overview.regionPolicyCount)" />
      </FsusKeyValueGrid>
      <div class="v3-switch-grid">
        <label class="v3-switch-row">
          <span>{{ t('admin.v3.mod.globalComments') }}</span>
          <FsusSwitch
            :model-value="globalState.globalCommentsEnabled"
            :disabled="actionBusy || loading"
            @update:model-value="v => toggleGlobalState('globalCommentsEnabled', Boolean(v))"
          />
        </label>
        <label class="v3-switch-row">
          <span>{{ t('admin.v3.mod.globalAnonymous') }}</span>
          <FsusSwitch
            :model-value="globalState.globalAnonymousEnabled"
            :disabled="actionBusy || loading"
            @update:model-value="v => toggleGlobalState('globalAnonymousEnabled', Boolean(v))"
          />
        </label>
        <label class="v3-switch-row">
          <span>{{ t('admin.v3.mod.globalPreMod') }}</span>
          <FsusSwitch
            :model-value="globalState.globalPreModeration"
            :disabled="actionBusy || loading"
            @update:model-value="v => toggleGlobalState('globalPreModeration', Boolean(v))"
          />
        </label>
      </div>
    </FsusSettingsSection>

    <FsusSettingsSection :title="t('admin.v3.mod.dictTitle')" v-bind="({ 'data-fsus-density': 'compact' }) as HTMLAttributes">
      <FsusResourceList v-if="dictionaries.length">
        <FsusResourceListItem v-for="dict in dictionaries" :key="dict.id">
          <div class="v3-row">
            <div class="v3-row-main">
              <strong>{{ dict.name }} (<code>{{ dict.id }}</code>)</strong>
              <div class="v3-meta">
                <FsusTag size="sm" :tone="dict.enabled ? 'success' : 'neutral'">{{ dict.kind }}</FsusTag>
                <span>v{{ dict.currentVersion }}</span>
                <span>{{ dict.wordCount }} terms</span>
              </div>
            </div>
            <FsusInlineActions v-bind="({ 'data-fsus-density': 'compact' }) as HTMLAttributes">
              <FsusButton native-type="button" variant="ghost" @click="toggleDictionary(dict)">
                {{ dict.enabled ? t('admin.v3.disable') : t('admin.v3.enable') }}
              </FsusButton>
              <FsusButton v-if="dict.currentVersion > 1" native-type="button" variant="ghost" @click="rollbackDictionary(dict)">
                {{ t('admin.v3.mod.dictRollback') }}
              </FsusButton>
            </FsusInlineActions>
          </div>
        </FsusResourceListItem>
      </FsusResourceList>
      <FsusEmptyState v-else :title="t('admin.v3.empty')" />

      <form class="v3-form" @submit.prevent="saveAndReloadDictionary">
        <div class="v3-field-grid">
          <div class="v3-field">
            <label for="v3-dict-id">Dictionary ID</label>
            <FsusInput id="v3-dict-id" :model-value="dictForm.id" @update:model-value="v => dictForm.id = String(v)" placeholder="default-sensitive"  v-bind="{ required: true }" />
          </div>
          <div class="v3-field">
            <label for="v3-dict-kind">Kind</label>
            <FsusSelect
              :model-value="dictForm.kind"
              :options="[...dictKindOptions]"
              v-bind="({ id: 'v3-dict-kind', 'aria-label': 'Kind' }) as HTMLAttributes"
              @update:model-value="v => dictForm.kind = v === 'ad' ? 'ad' : 'sensitive'"
            />
          </div>
          <div class="v3-field">
            <label for="v3-dict-name">Name</label>
            <FsusInput id="v3-dict-name" :model-value="dictForm.name" @update:model-value="v => dictForm.name = String(v)" />
          </div>
        </div>
        <div class="v3-field">
          <label for="v3-dict-content">Terms (one per line)</label>
          <FsusInput id="v3-dict-content" :model-value="dictForm.content" @update:model-value="v => dictForm.content = String(v)" type="textarea" v-bind="{ rows: 3, required: true }" />
        </div>
        <FsusInlineActions v-bind="({ 'data-fsus-density': 'compact' }) as HTMLAttributes">
          <FsusButton native-type="submit" variant="primary" :loading="actionBusy">{{ t('admin.v3.mod.dictSaveReload') }}</FsusButton>
        </FsusInlineActions>
      </form>
    </FsusSettingsSection>

    <FsusSettingsSection :title="t('admin.v3.mod.modelTitle')" v-bind="({ 'data-fsus-density': 'compact' }) as HTMLAttributes">
      <FsusKeyValueGrid v-if="modelStatus" v-bind="({ 'data-fsus-density': 'compact' }) as HTMLAttributes">
        <FsusKeyValueItem label="Model ID"><code>{{ modelStatus.modelId }}</code></FsusKeyValueItem>
        <FsusKeyValueItem label="Version" :value="String(modelStatus.version)" />
        <FsusKeyValueItem label="Threshold" :value="String(modelStatus.threshold)" />
        <FsusKeyValueItem label="Tokens" :value="String(modelStatus.tokenCount)" />
      </FsusKeyValueGrid>
      <form class="v3-form" @submit.prevent="reloadAntiSpamModel">
        <div class="v3-field-grid">
          <div class="v3-field">
            <label for="v3-model-id">Model ID</label>
            <FsusInput id="v3-model-id" :model-value="modelForm.id" @update:model-value="v => modelForm.id = String(v)" />
          </div>
          <div class="v3-field">
            <label for="v3-model-thr">Threshold</label>
            <FsusInput id="v3-model-thr" :model-value="modelForm.threshold" @update:model-value="v => modelForm.threshold = String(v)" />
          </div>
          <div class="v3-field">
            <label for="v3-model-weights">Token Weights JSON</label>
            <FsusInput id="v3-model-weights" :model-value="modelForm.weightsJson" @update:model-value="v => modelForm.weightsJson = String(v)" />
          </div>
        </div>
        <FsusInlineActions v-bind="({ 'data-fsus-density': 'compact' }) as HTMLAttributes">
          <FsusButton native-type="submit" :loading="actionBusy">{{ t('admin.v3.mod.modelReload') }}</FsusButton>
        </FsusInlineActions>
      </form>
      <form class="v3-form v3-divider-top" @submit.prevent="runReplay">
        <div class="v3-field">
          <label for="v3-replay-text">Sample comment text</label>
          <FsusInput id="v3-replay-text" :model-value="replayForm.text" @update:model-value="v => replayForm.text = String(v)" type="textarea" v-bind="{ rows: 2, required: true }" />
        </div>
        <FsusInlineActions v-bind="({ 'data-fsus-density': 'compact' }) as HTMLAttributes">
          <FsusButton native-type="submit" variant="primary" :loading="actionBusy">{{ t('admin.v3.mod.replayRun') }}</FsusButton>
        </FsusInlineActions>
        <FsusAlert
          v-if="replayResult"
          :tone="replayResult.blocked ? 'danger' : (replayResult.requiresModeration ? 'warning' : 'success')"
          :title="`blocked=${replayResult.blocked} · preMod=${replayResult.requiresModeration} · spamScore=${replayResult.spamScore.toFixed(3)} · ${replayResult.reason || 'ok'}`"
          :closable="false"
          show-icon
        />
      </form>
    </FsusSettingsSection>

    <FsusSettingsSection :title="t('admin.v3.mod.regionTitle')" v-bind="({ 'data-fsus-density': 'compact' }) as HTMLAttributes">
      <form class="v3-form" @submit.prevent="saveRegionPolicy">
        <div class="v3-field-grid">
          <div class="v3-field">
            <label for="v3-reg-code">Region Code</label>
            <FsusInput id="v3-reg-code" :model-value="regionForm.regionCode" @update:model-value="v => regionForm.regionCode = String(v)" placeholder="CN / EU / US"  v-bind="{ required: true }" />
          </div>
          <div class="v3-field">
            <label for="v3-reg-mode">Comment Mode</label>
            <FsusSelect
              :model-value="regionForm.commentMode"
              :options="[...regionCommentModeOptions]"
              v-bind="({ id: 'v3-reg-mode', 'aria-label': 'Comment Mode' }) as HTMLAttributes"
              @update:model-value="v => regionForm.commentMode = String(v || 'moderated')"
            />
          </div>
        </div>
        <div class="v3-switch-grid">
          <label class="v3-switch-row"><span>Pre-moderation</span><FsusSwitch v-model="regionForm.requirePreModeration" /></label>
          <label class="v3-switch-row"><span>Allow anonymous</span><FsusSwitch v-model="regionForm.allowAnonymous" /></label>
          <label class="v3-switch-row"><span>Auto-block keywords</span><FsusSwitch v-model="regionForm.autoBlockKeywords" /></label>
        </div>
        <FsusInlineActions v-bind="({ 'data-fsus-density': 'compact' }) as HTMLAttributes">
          <FsusButton native-type="submit" variant="primary" :loading="actionBusy">{{ t('admin.v3.mod.regionSave') }}</FsusButton>
          <FsusButton native-type="button" variant="ghost" :disabled="actionBusy" @click="previewRegionEffective">{{ t('admin.v3.mod.regionPreview') }}</FsusButton>
        </FsusInlineActions>
      </form>

      <FsusAlert
        v-if="effectivePreview"
        tone="info"
        :title="`${effectivePreview.regionCode}: mode=${effectivePreview.commentMode}, preMod=${effectivePreview.requirePreModeration}, allowAnon=${effectivePreview.allowAnonymous}`"
        :closable="false"
        show-icon
      />

      <FsusResourceList v-if="regionPolicies.length">
        <FsusResourceListItem v-for="pol in regionPolicies" :key="pol.regionCode">
          <div class="v3-row">
            <strong>{{ pol.regionCode }}</strong>
            <div class="v3-meta">
              <FsusTag size="sm" tone="info">{{ pol.commentMode }}</FsusTag>
              <span>preMod={{ pol.requirePreModeration }}</span>
              <span>anon={{ pol.allowAnonymous }}</span>
            </div>
          </div>
        </FsusResourceListItem>
      </FsusResourceList>

      <div class="v3-two-col v3-divider-top">
        <form class="v3-form" @submit.prevent="saveArticlePolicy">
          <div class="v3-field-grid">
            <div class="v3-field">
              <label for="v3-art-pol-id">Article ID</label>
              <FsusInput id="v3-art-pol-id" :model-value="articlePolicyForm.articleId" @update:model-value="v => articlePolicyForm.articleId = String(v)"  v-bind="{ inputmode: 'numeric', required: true }" />
            </div>
            <div class="v3-field">
              <label for="v3-art-pol-mode">Mode</label>
              <FsusSelect
                :model-value="articlePolicyForm.commentMode"
                :options="[...articleCommentModeOptions]"
                v-bind="({ id: 'v3-art-pol-mode', 'aria-label': 'Mode' }) as HTMLAttributes"
                @update:model-value="v => articlePolicyForm.commentMode = String(v || 'open')"
              />
            </div>
          </div>
          <FsusInlineActions v-bind="({ 'data-fsus-density': 'compact' }) as HTMLAttributes">
            <FsusButton native-type="button" variant="ghost" @click="loadArticlePolicy">{{ t('admin.v3.mod.articlePolicyLoad') }}</FsusButton>
            <FsusButton native-type="submit" :loading="actionBusy">{{ t('admin.v3.mod.articlePolicySave') }}</FsusButton>
          </FsusInlineActions>
        </form>

        <form class="v3-form" @submit.prevent="saveThreadPolicy">
          <div class="v3-field-grid">
            <div class="v3-field">
              <label for="v3-thr-art-id">Article ID</label>
              <FsusInput id="v3-thr-art-id" :model-value="threadPolicyForm.articleId" @update:model-value="v => threadPolicyForm.articleId = String(v)"  v-bind="{ inputmode: 'numeric', required: true }" />
            </div>
            <div class="v3-field">
              <label for="v3-thr-root-id">Root Comment ID</label>
              <FsusInput id="v3-thr-root-id" :model-value="threadPolicyForm.rootId" @update:model-value="v => threadPolicyForm.rootId = String(v)"  v-bind="{ inputmode: 'numeric', required: true }" />
            </div>
            <div class="v3-field">
              <label for="v3-thr-slow">Slow Mode (s)</label>
              <FsusInput id="v3-thr-slow" :model-value="threadPolicyForm.slowModeSeconds" @update:model-value="v => threadPolicyForm.slowModeSeconds = String(v)"  v-bind="{ inputmode: 'numeric' }" />
            </div>
          </div>
          <label class="v3-switch-row"><span>Lock thread</span><FsusSwitch v-model="threadPolicyForm.locked" /></label>
          <FsusInlineActions v-bind="({ 'data-fsus-density': 'compact' }) as HTMLAttributes">
            <FsusButton native-type="submit" :loading="actionBusy">{{ t('admin.v3.mod.threadPolicySave') }}</FsusButton>
          </FsusInlineActions>
        </form>
      </div>
    </FsusSettingsSection>
  </div>
</template>

<style scoped lang="scss">
@use '../admin-surface' as surface;

.v3-mod-panel { display: grid; gap: var(--fsus-space-4); min-inline-size: 0; }
@include surface.v3-workspace-primitives;
</style>
