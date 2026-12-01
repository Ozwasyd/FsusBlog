<script setup lang="ts">
import type { HTMLAttributes } from 'vue'
import { t, type MessageKey } from '../siteLocale'
import { computed, nextTick, ref, shallowRef, watch } from 'vue'
import {
  FsusAlert, FsusButton, FsusCopyableDetail, FsusEmptyState, FsusFormSection, FsusInlineActions,
  FsusKeyValueGrid, FsusKeyValueItem,
  FsusResourceList, FsusResourceListItem, FsusSelect, FsusSettingsSection,
} from '@ozwasyd/fsusui'
import { ApiError } from '../../../Contracts/aeds'
import { applyAppearance, readAdminAppearance, readAppearanceCatalog, readAppearanceFontDetail, readAppearanceHistory } from '../../../Contracts/admin-appearance'
import { isAdminSessionLost, useAdminRequests } from './adminSessionClear'

const props = defineProps<{ sessionSignal: AbortSignal }>()
const emit = defineEmits<{ 'session-lost': [error: unknown] }>()
const state = shallowRef<Awaited<ReturnType<typeof readAdminAppearance>>>()
const catalog = shallowRef<Awaited<ReturnType<typeof readAppearanceCatalog>>>()
const history = shallowRef<Awaited<ReturnType<typeof readAppearanceHistory>>>()
const historyBefore = shallowRef<bigint>()
const historyHeading = ref<HTMLElement>()
const fontDetail = shallowRef<Awaited<ReturnType<typeof readAppearanceFontDetail>>>()
const fontDetailHeading = ref<HTMLElement>()
const theme = ref('')
const font = ref('')
const busy = ref(false)
const notice = ref<MessageKey | ''>('')
const error = ref<MessageKey | ''>('')
const selectedFont = computed(() => catalog.value?.find(item => item.font && item.archive === font.value))
const themeOptions = computed(() => packageOptions(false))
const fontOptions = computed(() => packageOptions(true))
const canApply = computed(() => state.value && (theme.value !== state.value.theme || font.value !== state.value.font) &&
  (!theme.value || catalog.value?.some(item => !item.font && item.archive === theme.value)) &&
  (!font.value || selectedFont.value))

function packageOptions(isFont: boolean) {
  const current = isFont ? state.value?.font : state.value?.theme
  return [
    ...(current && !catalog.value?.some(item => item.archive === current)
      ? [{ value: current, label: t('admin.unavailablePackage'), disabled: true }] : []),
    { value: '', label: t('admin.builtIn') },
    ...(catalog.value?.filter(item => item.font === isFont)
      .map(item => ({ value: item.archive, label: `${item.id} ${item.version}` })) ?? []),
  ]
}

async function read(request: AbortSignal) {
  const [next, packages] = await Promise.all([readAdminAppearance(request), readAppearanceCatalog(request)])
  if (request.aborted) return
  state.value = next
  catalog.value = packages
  fontDetail.value = undefined
  history.value = undefined
  historyBefore.value = undefined
  theme.value = next.theme
  font.value = next.font
}

function readFontDetail(archive: string) {
  return run(async request => {
    fontDetail.value = undefined
    const detail = await readAppearanceFontDetail(archive, request)
    if (request.aborted || selectedFont.value?.archive !== archive) return
    fontDetail.value = detail
    await nextTick()
    if (!request.aborted) fontDetailHeading.value?.focus()
  }, 'admin.fontPackageUnavailable')
}

function readHistory(before?: bigint) {
  return run(async request => {
    const next = await readAppearanceHistory(before, request)
    if (request.aborted) return
    history.value = next
    historyBefore.value = before
    await nextTick()
    if (!request.aborted) historyHeading.value?.focus()
  })
}

function historyTime(unixMs: bigint) {
  return new Date(Number(unixMs)).toISOString()
}

function name(digest: string) {
  return digest.length ? catalog.value?.find(item => item.archive === digest)?.id ?? t('admin.unavailablePackage') : t('admin.builtIn')
}

async function run(action: (request: AbortSignal) => Promise<void>,
  unavailable: MessageKey = 'admin.appearanceUnavailable') {
  if (busy.value || props.sessionSignal.aborted) return
  const request = requests.signal()
  busy.value = true
  error.value = ''
  notice.value = ''
  try {
    await action(request)
  } catch (cause) {
    if (request.aborted) return
    if (isAdminSessionLost(cause)) emit('session-lost', cause)
    else if (cause instanceof ApiError && cause.status === 404) error.value = unavailable
    else if (cause instanceof ApiError && cause.status === 403) error.value = 'admin.appearanceForbidden'
    else if (cause instanceof ApiError && cause.status === 409) {
      state.value = undefined
      error.value = 'admin.appearanceChanged'
    } else error.value = 'admin.appearanceRequestFailed'
  } finally {
    busy.value = false
  }
}

function apply(rollback: boolean) {
  const current = state.value
  if (!current || (rollback ? !current.canRollback : !canApply.value)) return
  return run(async request => {
    await applyAppearance({ expectedRevision: current.revision, currentTheme: current.theme, currentFont: current.font,
      theme: rollback ? current.previousTheme : theme.value, font: rollback ? current.previousFont : font.value, rollback }, request)
    await read(request)
    if (!request.aborted) notice.value = rollback ? 'admin.appearanceRestored' : 'admin.appearanceApplied'
  })
}

watch(font, () => { fontDetail.value = undefined }, { flush: 'sync' })
const requests = useAdminRequests(() => props.sessionSignal, () => {
  state.value = undefined
  catalog.value = undefined
  history.value = undefined
  historyBefore.value = undefined
  fontDetail.value = undefined
  theme.value = ''
  font.value = ''
  notice.value = ''
  error.value = ''
})
</script>

<template>
  <FsusSettingsSection v-bind="({ 'aria-labelledby': 'admin-appearance' }) as HTMLAttributes">
    <header class="appearance-heading">
      <h2 id="admin-appearance">{{ t('admin.siteAppearance') }}</h2>
      <FsusButton :loading="busy" @click="run(read)">{{ t('admin.checkAppearance') }}</FsusButton>
    </header>

    <FsusAlert v-if="error" :title="t(error)" tone="danger" :closable="false" />
    <p v-if="notice" class="appearance-status" role="status">{{ t(notice) }}</p>

    <template v-if="state && catalog">
      <div class="appearance-summary">
        <p class="appearance-active">{{ t('admin.activeAppearance', { theme: name(state.theme), font: name(state.font) }) }}</p>
        <FsusAlert v-if="!state.serving" :title="t('admin.appearanceFallback')" tone="warning" :closable="false" />
      </div>

      <FsusFormSection>
        <div class="appearance-fields">
          <div class="appearance-field">
            <label for="admin-appearance-theme">{{ t('admin.theme') }}</label>
            <FsusSelect v-model="theme" :options="themeOptions" :disabled="busy" v-bind="({ 'id': 'admin-appearance-theme', 'aria-label': t('admin.theme') }) as HTMLAttributes" />
          </div>
          <div class="appearance-field">
            <label for="admin-appearance-font">{{ t('admin.font') }}</label>
            <FsusSelect v-model="font" :options="fontOptions" :disabled="busy" v-bind="({ 'id': 'admin-appearance-font', 'aria-label': t('admin.font') }) as HTMLAttributes" />
          </div>
        </div>
        <FsusInlineActions>
          <FsusButton variant="primary" :disabled="busy || !canApply" @click="apply(false)">{{ t('admin.applyAppearance') }}</FsusButton>
          <FsusButton v-if="state.canRollback" :disabled="busy" @click="apply(true)">
            {{ t('admin.restoreAppearance', { theme: name(state.previousTheme), font: name(state.previousFont) }) }}
          </FsusButton>
          <FsusButton v-if="selectedFont" :disabled="busy" @click="readFontDetail(selectedFont.archive)">
            {{ t('admin.fontDetails') }}
          </FsusButton>
          <FsusButton :disabled="busy" @click="readHistory()">
            {{ historyBefore === undefined ? t('admin.checkAppearanceHistory') : t('admin.latestAppearance') }}
          </FsusButton>
        </FsusInlineActions>
      </FsusFormSection>

      <FsusSettingsSection v-if="fontDetail" class="font-details" v-bind="({ 'aria-labelledby': 'admin-font-details' }) as HTMLAttributes">
        <h3 id="admin-font-details" ref="fontDetailHeading" tabindex="-1">{{ t('admin.fontDetails') }}</h3>
        <p>{{ fontDetail.name || fontDetail.id }} {{ fontDetail.version }}</p>
        <FsusKeyValueGrid>
          <FsusKeyValueItem v-if="fontDetail.family" :label="t('admin.fontFamily')" :value="fontDetail.family" />
          <FsusKeyValueItem :label="t('admin.archiveSha')">
            <FsusCopyableDetail :value="fontDetail.archiveDigest" />
          </FsusKeyValueItem>
          <FsusKeyValueItem
            :label="t('admin.fontFace')"
            :value="t('admin.fontFaceDescription', { weight: fontDetail.faceWeight, style: fontDetail.faceStyle, bytes: fontDetail.faceBytes })"
          />
          <FsusKeyValueItem :label="t('admin.faceSha')">
            <FsusCopyableDetail :value="fontDetail.faceDigest" />
          </FsusKeyValueItem>
          <FsusKeyValueItem v-if="fontDetail.unicodeRange" :label="t('admin.unicodeRange')">
            <code>{{ fontDetail.unicodeRange }}</code>
          </FsusKeyValueItem>
          <FsusKeyValueItem
            v-if="fontDetail.sourceKind"
            :label="t('admin.source')"
            :value="`${fontDetail.sourcePackage} ${fontDetail.sourceVersion} · ${fontDetail.sourceUpstream} (${fontDetail.sourceKind})`"
          />
          <FsusKeyValueItem :label="t('admin.license')" :value="fontDetail.licenseName" />
        </FsusKeyValueGrid>
        <pre class="font-license-text">{{ fontDetail.licenseText }}</pre>
      </FsusSettingsSection>

      <FsusSettingsSection v-if="history" v-bind="({ 'aria-labelledby': 'admin-appearance-history' }) as HTMLAttributes">
        <h3 id="admin-appearance-history" ref="historyHeading" tabindex="-1">{{ t('admin.appearanceHistory') }}</h3>
        <FsusEmptyState v-if="history.items.length === 0" :title="t('admin.noAppearanceHistory')" />
        <FsusResourceList v-else class="appearance-history">
          <FsusResourceListItem
            v-for="change in history.items"
            :key="String(change.revision)"
            :title="t('admin.appearanceRevision', { action: change.rollback ? t('admin.rolledBack') : t('admin.applied'), revision: String(change.revision) })"
          >
            <span class="appearance-history-meta">
              <time :datetime="historyTime(change.happenedUnixMs)">{{ historyTime(change.happenedUnixMs) }}</time>
              · {{ change.actor }}
            </span>
            <FsusKeyValueGrid>
              <FsusKeyValueItem :label="t('admin.themeArchive')">
                <code>{{ change.previousTheme || t('admin.builtIn') }}</code> → <code>{{ change.theme || t('admin.builtIn') }}</code>
              </FsusKeyValueItem>
              <FsusKeyValueItem :label="t('admin.fontArchive')">
                <code>{{ change.previousFont || t('admin.builtIn') }}</code> → <code>{{ change.font || t('admin.builtIn') }}</code>
              </FsusKeyValueItem>
            </FsusKeyValueGrid>
          </FsusResourceListItem>
        </FsusResourceList>
        <div v-if="history.nextBefore" class="appearance-history-more">
          <FsusButton :disabled="busy" @click="readHistory(history.nextBefore ?? undefined)">
            {{ t('admin.earlierAppearance') }}
          </FsusButton>
        </div>
      </FsusSettingsSection>
    </template>
  </FsusSettingsSection>
</template>

<style scoped lang="scss">
@use '../shared-fields' as fields;
.appearance-status, .appearance-active { margin: 0; font-size: var(--fsus-typography-caption-md-size); color: var(--fsus-color-text-primary); }
.appearance-heading { display: flex; flex-wrap: wrap; align-items: flex-start; justify-content: space-between; gap: var(--fsus-space-3); margin-block-end: var(--fsus-space-4); }
.appearance-heading h2 { margin: 0; font-size: var(--fsus-typography-heading-sm-size); }
.appearance-history-meta { color: var(--fsus-color-text-muted); font-size: var(--fsus-typography-caption-md-size); }
.appearance-summary { display: grid; gap: 8px; }
.appearance-fields { display: grid; grid-template-columns: repeat(auto-fit, minmax(240px, 1fr)); gap: 12px; }
.appearance-field { display: grid; gap: 6px; }
.appearance-field label { @include fields.admin-label; }
.font-license-text { margin: 0; padding: 12px; border: 1px solid var(--fsus-color-border-lighter); border-radius: var(--fsus-radius-control, 6px); background: var(--fsus-color-surface-raised, var(--fsus-color-fill-light)); color: var(--fsus-color-text-muted); font-size: var(--fsus-typography-caption-sm-size); line-height: 1.5; white-space: pre-wrap; overflow-wrap: anywhere; max-height: 16rem; overflow: auto; }
.appearance-history-more { display: flex; justify-content: flex-start; }
</style>
