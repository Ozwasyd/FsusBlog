<script setup lang="ts">
import type { HTMLAttributes, InputHTMLAttributes } from 'vue'
import { computed, nextTick, onMounted, onScopeDispose, reactive, ref, shallowRef } from 'vue'
import {
  FsusInput, FsusAlert, FsusButton, FsusCheckbox, FsusColorPicker, FsusFormSection, FsusInlineActions,
  FsusSegmentedControl, FsusSettingsSection, FsusSkeleton, FsusTag, type FsusSegmentOption,
} from '@ozwasyd/fsusui'
import { ApiError } from '../../contracts/aeds'
import {
  readAdminSiteConfig, saveAdminSiteConfig, validCopyrightStartYear, validSiteColor, validSiteEmail, validSiteText, validSiteUrl,
  type AdminSiteConfigCommand, type AdminSiteConfigState, type SiteConfigFieldError,
} from '../../contracts/admin-site-config'
import { WireLimits } from '../../contracts/wire-constants.generated'
import { applySiteBrand, bumpSiteConfigEpoch, safeBrandAssetUrl } from '../siteBrand'
import { t, type MessageKey } from '../siteLocale'
import { useDelayedBusy } from '../delayedBusy'
import { isAdminSessionLost, useAdminRequests } from './adminSessionClear'
import AdminSiteConfigFields from './AdminSiteConfigFields.vue'
import { fieldId, fieldInputAttrs, fieldLabel, type FieldKey, type SiteConfigField, type SiteConfigFieldControls } from './siteConfigFields'

const props = defineProps<{ sessionSignal: AbortSignal }>()
const emit = defineEmits<{ 'session-lost': [error: unknown] }>()

type ConfigTab = 'seo' | 'brand' | 'compliance'
type FormModel = Record<FieldKey, string> & { complianceEnabled: boolean; regionMode: 'global' | 'mainland-cn' }

const shortTextFields = new Set<FieldKey>(['manifestName', 'manifestShortName', 'copyrightOwner', 'contentLicenseName', 'operatorName'])
const assetUrlFields = new Set<FieldKey>([
  'ogImage', 'faviconSvgUrl', 'faviconIcoUrl', 'faviconPngUrl', 'appleTouchIconUrl',
  'pwaIcon192Url', 'pwaIcon512Url', 'pwaMaskableIconUrl', 'siteLogoUrl', 'siteLogoDarkUrl', 'siteWordmarkUrl',
])
const seoFields: readonly SiteConfigField[] = [
  { key: 'title', hint: 'admin.siteConfig.siteTitleHint', autocomplete: 'organization', required: true },
  { key: 'author', hint: 'admin.siteConfig.authorHint', autocomplete: 'name', required: true },
  { key: 'description', hint: 'admin.siteConfig.descriptionHint', type: 'textarea', autosize: { minRows: 3, maxRows: 6 } },
  { key: 'ogImage', hint: 'admin.siteConfig.assetUrlHint', placeholder: '/assets/og.png', identifier: true },
]
const brandLogos: readonly SiteConfigField[] = [
  { key: 'siteLogoUrl', placeholder: '/assets/logo.svg', hintId: 'site-config-hint-brand-urls', identifier: true },
  { key: 'siteLogoDarkUrl', placeholder: '/assets/logo-dark.svg', hintId: 'site-config-hint-brand-urls', identifier: true },
  { key: 'siteWordmarkUrl', hint: 'admin.siteConfig.siteWordmarkHint', placeholder: '/assets/wordmark.svg', identifier: true },
]
const favicons: readonly SiteConfigField[] = [
  { key: 'faviconSvgUrl', placeholder: '/assets/favicon/favicon.svg', identifier: true },
  { key: 'faviconIcoUrl', placeholder: '/assets/favicon/favicon.ico', identifier: true },
  { key: 'faviconPngUrl', placeholder: '/assets/favicon/favicon-32x32.png', identifier: true },
  { key: 'appleTouchIconUrl', placeholder: '/assets/favicon/apple-touch-icon.png', identifier: true },
]
const pwaIcons: readonly SiteConfigField[] = [
  { key: 'pwaIcon192Url', placeholder: '/assets/favicon/android-chrome-192x192.png', identifier: true },
  { key: 'pwaIcon512Url', placeholder: '/assets/favicon/android-chrome-512x512.png', identifier: true },
  { key: 'pwaMaskableIconUrl', placeholder: '/assets/favicon/maskable-icon-512x512.png', identifier: true },
]
const manifestColors = { themeColor: { fallback: '#2A599C', manifestKey: 'theme_color' }, backgroundColor: { fallback: '#FFFFFF', manifestKey: 'background_color' } } as const
const manifestNames: readonly SiteConfigField[] = [
  { key: 'manifestName', hint: 'admin.siteConfig.manifestNameHint' },
  { key: 'manifestShortName', hint: 'admin.siteConfig.manifestShortNameHint' },
]
const registrationFields: readonly SiteConfigField[] = [
  { key: 'icpRecordNumber', identifier: true },
  { key: 'icpRecordUrl', hint: 'admin.siteConfig.icpUrlHint', placeholder: 'https://beian.miit.gov.cn/', identifier: true },
  { key: 'policeRecordNumber', identifier: true },
  { key: 'policeRecordUrl', hint: 'admin.siteConfig.policeUrlHint', placeholder: 'https://beian.mps.gov.cn/', identifier: true },
]
const policeBadgeFields: readonly SiteConfigField[] = [
  { key: 'policeBadgeIconUrl', hint: 'admin.siteConfig.assetUrlHint', placeholder: '/assets/police-badge.png', identifier: true },
]
const copyrightFields: readonly SiteConfigField[] = [
  { key: 'copyrightOwner' },
  { key: 'copyrightStartYear', hint: 'admin.siteConfig.copyrightStartYearHint', placeholder: '2024', identifier: true, inputmode: 'numeric' },
]
const copyrightTextFields: readonly SiteConfigField[] = [
  { key: 'copyrightText', type: 'textarea', autosize: { minRows: 2, maxRows: 4 } },
]
const licenseFields: readonly SiteConfigField[] = [
  { key: 'contentLicenseName', placeholder: 'CC BY 4.0' },
  { key: 'contentLicenseUrl', hint: 'admin.siteConfig.httpsUrlHint', placeholder: 'https://creativecommons.org/licenses/by/4.0/', identifier: true },
]
const operatorFields: readonly SiteConfigField[] = [
  { key: 'operatorName' },
  { key: 'contactEmail', type: 'email', hint: 'admin.siteConfig.contactEmailHint', placeholder: 'contact@example.com', identifier: true, autocomplete: 'email' },
]

const fieldKeys = (fields: readonly SiteConfigField[]) => fields.map(({ key }) => key)
const tabFields: Record<ConfigTab, readonly FieldKey[]> = {
  seo: fieldKeys(seoFields),
  brand: [...fieldKeys([...brandLogos, ...favicons, ...manifestNames]), 'themeColor', 'backgroundColor', ...fieldKeys(pwaIcons)],
  compliance: fieldKeys([...copyrightFields, ...copyrightTextFields, ...licenseFields, ...registrationFields, ...policeBadgeFields, ...operatorFields]),
}
const fieldTabs = Object.fromEntries(
  (Object.entries(tabFields) as [ConfigTab, readonly FieldKey[]][]).flatMap(([tab, keys]) => keys.map(key => [key, tab])),
) as Readonly<Record<FieldKey, ConfigTab>>
const fieldOrder = Object.values(tabFields).flat()
const textFields = (read: (field: FieldKey) => string) =>
  Object.fromEntries(fieldOrder.map(field => [field, read(field)])) as Record<FieldKey, string>
const emptyForm = (): FormModel => ({ ...textFields(() => ''), complianceEnabled: false, regionMode: 'global' })

const state = shallowRef<AdminSiteConfigState>()
const form = reactive<FormModel>(emptyForm())
const activeTab = ref<ConfigTab>('seo')
const loading = ref(false)
const refreshLoading = useDelayedBusy(() => loading.value)
const saving = ref(false)
const stale = ref(false)
const confirmed = ref(false)
const submitted = ref(false)
const error = ref<MessageKey | ''>('')
const notice = ref<MessageKey | ''>('')
const touched = reactive<Partial<Record<FieldKey, boolean>>>({})
const brokenPreviewUrls = ref<Record<string, boolean>>({})
const liveAnnouncement = ref('')
let announceTimer: ReturnType<typeof setTimeout> | undefined
let announcedField: FieldKey | undefined

const selectTab = (value: string | number) => { activeTab.value = value === 'brand' || value === 'compliance' ? value : 'seo' }
const regionModeOptions = computed<FsusSegmentOption[]>(() => [
  { value: 'global', label: t('admin.siteConfig.regionGlobal') },
  { value: 'mainland-cn', label: t('admin.siteConfig.regionMainland') },
])

function stateToForm(source: AdminSiteConfigState): FormModel {
  return {
    ...textFields(field => field === 'copyrightStartYear' ? (source.copyrightStartYear> 0 ? String(source.copyrightStartYear) : '') : source[field]),
    complianceEnabled: source.complianceEnabled,
    regionMode: source.regionMode === 'mainland-cn' ? 'mainland-cn' : 'global',
  }
}

function applyFormValues(values: FormModel) {
  Object.assign(form, values)
  for (const key of fieldOrder) delete touched[key]
  submitted.value = confirmed.value = false
  brokenPreviewUrls.value = {}
  clearAnnouncement()
}

function parseYear(raw: string): number | null {
  const trimmed = raw.trim()
  return !trimmed ? null : /^\d{4}$/.test(trimmed) ? Number(trimmed) : -1
}

function validateField(field: FieldKey): SiteConfigFieldError | null {
  if (shortTextFields.has(field)) return validSiteText(form[field], WireLimits.SiteConfigShortTextBytes)
  if (assetUrlFields.has(field)) return validSiteUrl(form[field], { asset: true })
  switch (field) {
    case 'themeColor': case 'backgroundColor': return validSiteColor(form[field])
    case 'icpRecordNumber': case 'policeRecordNumber': return validSiteText(form[field], WireLimits.SiteConfigRecordNumberBytes)
    case 'title': return validSiteText(form.title, WireLimits.SiteConfigTitleBytes, true)
    case 'author': return validSiteText(form.author, WireLimits.SiteConfigAuthorBytes, true)
    case 'description': return validSiteText(form.description, WireLimits.SiteConfigDescriptionBytes, false, true)
    case 'copyrightStartYear': return validCopyrightStartYear(parseYear(form.copyrightStartYear))
    case 'copyrightText': return validSiteText(form.copyrightText, WireLimits.SiteConfigCopyrightTextBytes, false, true)
    case 'contentLicenseUrl': return validSiteUrl(form.contentLicenseUrl, { label: form.contentLicenseName })
    case 'icpRecordUrl': return validSiteUrl(form.icpRecordUrl, { label: form.icpRecordNumber })
    case 'policeRecordUrl': return validSiteUrl(form.policeRecordUrl, { label: form.policeRecordNumber })
    case 'policeBadgeIconUrl': return validSiteUrl(form.policeBadgeIconUrl, { asset: true, label: form.policeRecordNumber })
    case 'contactEmail': return validSiteEmail(form.contactEmail)
    default: return null
  }
}

const allErrors = computed(() => {
  const map: Partial<Record<FieldKey, SiteConfigFieldError>> = {}
  for (const key of fieldOrder) {
    const issue = validateField(key)
    if (issue) map[key] = issue
  }
  return map
})

const visibleError = (field: FieldKey) => (submitted.value || touched[field]) ? allErrors.value[field] : undefined
const errorMessage = (code: SiteConfigFieldError) => t(`admin.siteConfig.error.${code}` as MessageKey)

const fieldControls: SiteConfigFieldControls = {
  values: form,
  get disabled() { return saving.value },
  error(field) {
    const issue = visibleError(field)
    return issue ? errorMessage(issue) : ''
  },
  change(field, value) { form[field] = value },
  input: onInput,
  blur: onBlur,
}

function clearAnnouncement() {
  if (announceTimer !== undefined) { clearTimeout(announceTimer); announceTimer = undefined }
  liveAnnouncement.value = ''
  announcedField = undefined
}

function onBlur(field: FieldKey) {
  touched[field] = true
  const issue = allErrors.value[field]
  if (issue) {
    clearAnnouncement()
    announcedField = field
    announceTimer = setTimeout(() => { liveAnnouncement.value = `${t(fieldLabel(field))}: ${errorMessage(issue)}` }, 500)
  } else if (announcedField === field) clearAnnouncement()
}

function onInput(field: FieldKey) {
  confirmed.value = false
  notice.value = ''
  if (error.value === 'admin.siteConfig.validationSummary') error.value = ''
  if (announcedField === field && !allErrors.value[field]) clearAnnouncement()
}

function buildCommand(current: AdminSiteConfigState): AdminSiteConfigCommand {
  const year = parseYear(form.copyrightStartYear)
  return {
    expectedRevision: current.revision, expectedDigest: current.digest,
    ...textFields(field => form[field].trim()),
    complianceEnabled: form.complianceEnabled, regionMode: form.regionMode,
    copyrightStartYear: year && year> 0 ? year : 0,
  }
}

const isDirty = computed(() => {
  if (!state.value) return false
  const baseline = stateToForm(state.value)
  return (Object.keys(baseline) as (keyof FormModel)[]).some(key => {
    const a = baseline[key], b = form[key]
    return typeof a === 'string' && typeof b === 'string' ? a.trim() !== b.trim() : a !== b
  })
})

const tabErrorCount = computed(() => {
  const counts: Record<ConfigTab, number> = { seo: 0, brand: 0, compliance: 0 }
  for (const key of fieldOrder) if (visibleError(key)) counts[fieldTabs[key]] += 1
  return counts
})

const sectionDescription = computed(() => !state.value ? '' : state.value.revision === 0n
  ? t('admin.siteConfig.baselineDesc')
  : t('admin.siteConfig.overrideDesc', { revision: state.value.revision.toString() }))

const activePreview = (url: string) => (url && !brokenPreviewUrls.value[url] ? url : '')
const previewOrigin = computed(() => state.value?.origin || window.location.origin)
const previewOgUrl = computed(() => activePreview(safeBrandAssetUrl(form.ogImage)))
const previewLightLogo = computed(() => activePreview(safeBrandAssetUrl(form.siteLogoUrl)))
const previewDarkLogo = computed(() => activePreview(safeBrandAssetUrl(form.siteLogoDarkUrl) || safeBrandAssetUrl(form.siteLogoUrl)))
const brandPreviews = { light: { label: 'admin.siteConfig.previewLight', logo: previewLightLogo }, dark: { label: 'admin.siteConfig.previewDark', logo: previewDarkLogo } } as const
const previewWordmark = computed(() => activePreview(safeBrandAssetUrl(form.siteWordmarkUrl)))
const previewPoliceBadge = computed(() => activePreview(safeBrandAssetUrl(form.policeBadgeIconUrl)))
const manifestPreviewName = computed(() => form.manifestName.trim() || form.title.trim() || "Fsu's Blog")
const manifestPreviewShortName = computed(() => form.manifestShortName.trim() || manifestPreviewName.value)
const manifestIconCount = computed(() => {
  const custom = [form.pwaIcon192Url, form.pwaIcon512Url, form.pwaMaskableIconUrl].filter(v => safeBrandAssetUrl(v).length > 0).length
  return custom > 0 ? custom : 4
})

const currentYear = new Date().getFullYear()
const previewCopyright = computed(() => {
  const start = form.complianceEnabled ? parseYear(form.copyrightStartYear) : null
  const years = start && start>= 1990 && start < currentYear ? `${start}–${currentYear}` : currentYear
  const owner = (form.complianceEnabled ? form.copyrightOwner.trim() : '') || form.author.trim()
  const statement = (form.complianceEnabled ? form.copyrightText.trim() : '') || t('nav.rightsReserved')
  return ['©', years, owner, statement].filter(Boolean).join(' ')
})
const registrationUrl = (number: string, url: string, fallback: string) => number.trim() ? url.trim() || fallback : ''
const previewIcpUrl = computed(() => registrationUrl(form.icpRecordNumber, form.icpRecordUrl, 'https://beian.miit.gov.cn/'))
const previewPoliceUrl = computed(() => registrationUrl(form.policeRecordNumber, form.policeRecordUrl, 'https://beian.mps.gov.cn/'))

function markPreviewBroken(url: string) {
  if (url && !brokenPreviewUrls.value[url]) brokenPreviewUrls.value = { ...brokenPreviewUrls.value, [url]: true }
}

const pickerColor = (raw: string, fallback: string) => (/^#[0-9a-fA-F]{6}$/.test(raw.trim()) ? raw.trim() : fallback)
function setColor(field: 'themeColor' | 'backgroundColor', value: string) {
  form[field] = value; touched[field] = true; onInput(field)
}
const clearColor = (field: 'themeColor' | 'backgroundColor') => setColor(field, '')
const configTabOptions = computed<FsusSegmentOption[]>(() => [
  { value: 'seo', label: t('admin.siteConfig.tabSeo') + (tabErrorCount.value.seo > 0 ? ` (${tabErrorCount.value.seo})` : '') },
  { value: 'brand', label: t('admin.siteConfig.tabBrand') + (tabErrorCount.value.brand > 0 ? ` (${tabErrorCount.value.brand})` : '') },
  { value: 'compliance', label: t('admin.siteConfig.tabCompliance') + (tabErrorCount.value.compliance > 0 ? ` (${tabErrorCount.value.compliance})` : '') },
])

function resetForm() {
  if (!state.value) return
  applyFormValues(stateToForm(state.value))
  error.value = notice.value = ''
}

function clear() {
  state.value = undefined
  applyFormValues(emptyForm())
  loading.value = saving.value = stale.value = false
  error.value = notice.value = ''
}

const requests = useAdminRequests(() => props.sessionSignal, clear)

async function load() {
  if (props.sessionSignal.aborted) return
  const req = requests.start()
  loading.value = true; error.value = ''
  try {
    const next = await readAdminSiteConfig(req.signal)
    if (req.signal.aborted) return
    state.value = next; stale.value = false
    applyFormValues(stateToForm(next))
  } catch (cause) {
    if (req.signal.aborted) return
    if (isAdminSessionLost(cause)) emit('session-lost', cause)
    else error.value = 'admin.siteConfig.loadFailed'
  } finally {
    if (req.finish()) loading.value = false
  }
}

async function focusField(field: FieldKey) {
  activeTab.value = fieldTabs[field]
  await nextTick()
  const el = document.getElementById(`site-config-field-${field}`)
  if (el instanceof HTMLElement) { el.focus(); el.scrollIntoView({ block: 'nearest' }) }
}

async function submit() {
  if (!state.value || saving.value || loading.value || stale.value || !isDirty.value || !confirmed.value) return
  submitted.value = true
  for (const key of fieldOrder) touched[key] = true
  const firstInvalid = fieldOrder.find(key => Boolean(allErrors.value[key]))
  if (firstInvalid) { error.value = 'admin.siteConfig.validationSummary'; await focusField(firstInvalid); return }

  const command = buildCommand(state.value)
  const req = requests.start()
  saving.value = true; error.value = notice.value = ''
  try {
    await saveAdminSiteConfig(command, req.signal)
    if (req.signal.aborted) return
    stale.value = true
    applySiteBrand({
      title: command.title, author: command.author, siteLogoUrl: command.siteLogoUrl,
      siteLogoDarkUrl: command.siteLogoDarkUrl, siteWordmarkUrl: command.siteWordmarkUrl,
    })
    bumpSiteConfigEpoch()
    const reloaded = await readAdminSiteConfig(req.signal)
    if (req.signal.aborted) return
    state.value = reloaded; stale.value = false
    applyFormValues(stateToForm(reloaded))
    notice.value = 'admin.siteConfig.saved'
  } catch (cause) {
    if (req.signal.aborted) return
    if (isAdminSessionLost(cause)) emit('session-lost', cause)
    else if (cause instanceof ApiError && cause.status === 409) {
      stale.value = true; confirmed.value = false; error.value = 'admin.siteConfig.conflict'
    } else if (cause instanceof Error && cause.name === 'NotAllowedError') error.value = 'admin.passkeyCanceled'
    else error.value = 'admin.siteConfig.saveFailed'
  } finally {
    req.finish(); saving.value = false
  }
}

onMounted(() => { void load() })
onScopeDispose(clearAnnouncement)
const colorInputAttrs = (field: 'themeColor' | 'backgroundColor') => ({ id: `site-config-field-${field}`, ...fieldInputAttrs(field, !!visibleError(field), { hintId: fieldId('hint', field), identifier: true }) } satisfies InputHTMLAttributes)
</script>

<template>
  <FsusSettingsSection
    class="admin-site-config"
    :title="t('admin.siteConfig.title')"
    :description="sectionDescription"
    v-bind="({ ...({ 'aria-busy': loading || saving }), 'data-fsus-density': 'compact' }) as HTMLAttributes"
  >
    <template #actions>
      <FsusButton native-type="button" :loading="refreshLoading" :disabled="saving" @click="load">{{ t('admin.siteConfig.refresh') }}</FsusButton>
    </template>

    <div class="visually-hidden" aria-live="polite">{{ liveAnnouncement }}</div>

    <FsusAlert v-if="error" :title="t(error)" tone="danger" :closable="false" show-icon />
    <FsusAlert v-if="notice" :title="t(notice)" tone="success" :closable="false" show-icon />

    <div v-if="loading && !state" class="site-config-loading" role="status">
      <p>{{ t('admin.siteConfig.loading') }}</p>
      <FsusSkeleton :rows="5" />
    </div>

    <form v-else-if="state" class="site-config-form" :aria-label="t('admin.siteConfig.title')" novalidate @submit.prevent="submit">
      <div class="site-config-nav">
        <FsusSegmentedControl
          :model-value="activeTab"
          :options="configTabOptions"
          v-bind="({ 'aria-label': t('admin.siteConfig.title') }) as HTMLAttributes"
          @update:model-value="selectTab"
        />
      </div>

      <div v-if="activeTab === 'seo'" class="site-config-split">
        <div class="site-config-fields">
          <AdminSiteConfigFields :fields="seoFields" :controls="fieldControls" />

          <div class="config-field">
            <span class="config-readonly-label">{{ t('admin.siteConfig.canonicalOrigin') }}</span>
            <span class="config-hint">{{ t('admin.siteConfig.canonicalOriginHint') }}</span>
            <code class="config-origin-value">{{ state.origin || t('admin.siteConfig.canonicalOriginUnset') }}</code>
          </div>
        </div>

        <aside class="site-config-preview-col" :aria-label="t('admin.siteConfig.searchPreview')">
          <div class="preview-card">
            <h3 class="preview-card-title">{{ t('admin.siteConfig.searchPreview') }}</h3>
            <div class="search-preview-box">
              <p class="search-preview-url">{{ previewOrigin }}</p>
              <p class="search-preview-title">{{ form.title.trim() || "Fsu's Blog" }}</p>
              <p class="search-preview-desc">{{ form.description.trim() || t('admin.siteConfig.descriptionHint') }}</p>
              <img v-if="previewOgUrl" class="search-preview-og" :src="previewOgUrl" alt="" decoding="async" referrerpolicy="no-referrer"
                @error="markPreviewBroken(previewOgUrl)">
            </div>
          </div>
        </aside>
      </div>

      <div v-else-if="activeTab === 'brand'" class="site-config-split">
        <div class="site-config-fields">
          <section class="config-fieldset">
            <h3 class="config-group-title">{{ t('admin.siteConfig.brandGroup') }}</h3>
            <p id="site-config-hint-brand-urls" class="config-hint">{{ t('admin.siteConfig.assetUrlHint') }}</p>
            <AdminSiteConfigFields :fields="brandLogos" :controls="fieldControls" />
          </section>

          <section class="config-fieldset">
            <h3 class="config-group-title">{{ t('admin.siteConfig.faviconGroup') }}</h3>
            <div class="config-grid-2">
              <AdminSiteConfigFields :fields="favicons" :controls="fieldControls" />
            </div>
          </section>

          <section class="config-fieldset">
            <h3 class="config-group-title">{{ t('admin.siteConfig.pwaGroup') }}</h3>
            <div class="config-grid-2">
              <AdminSiteConfigFields :fields="manifestNames" :controls="fieldControls" />
              <div v-for="({ fallback }, field) in manifestColors" :key="field" class="config-field">
                <label :for="`site-config-field-${field}`">{{ t(fieldLabel(field)) }}</label>
                <span :id="`site-config-hint-${field}`" class="config-hint">{{ t('admin.siteConfig.colorHint') }}</span>
                <div class="config-color-row">
                  <FsusColorPicker
                    :model-value="pickerColor(form[field], fallback)"
                    color-format="hex"
                    size="sm"
                    :disabled="saving"
                    :aria-label="t(fieldLabel(field))"
                    @update:model-value="value => setColor(field, String(value || ''))"
                  />
                  <FsusInput :model-value="form[field]" @update:model-value="value => form[field] = String(value)" :placeholder="fallback" :disabled="saving"
                    v-bind="colorInputAttrs(field)"
                    @blur="onBlur(field)" @input="onInput(field)" />
                  <FsusButton v-if="form[field]" native-type="button" variant="ghost" :disabled="saving" @click="clearColor(field)">
                    {{ t('admin.siteConfig.clearColor') }}
                  </FsusButton>
                </div>
                <p v-if="visibleError(field)" :id="`site-config-error-${field}`" class="config-error">{{ errorMessage(visibleError(field)!) }}</p>
              </div>
            </div>

            <AdminSiteConfigFields :fields="pwaIcons" :controls="fieldControls" />
          </section>
        </div>

        <aside class="site-config-preview-col" :aria-label="t('admin.siteConfig.brandPreview')">
          <div class="preview-card">
            <h3 class="preview-card-title">{{ t('admin.siteConfig.brandPreview') }}</h3>
            <div v-for="({ label, logo }, mode) in brandPreviews" :key="mode"
              class="brand-preview-strip" :class="`brand-preview-strip--${mode}`">
              <span class="brand-preview-tag">{{ t(label) }}</span>
              <div class="site-brand-mark">
                <img v-if="logo.value" class="site-brand-logo" :src="logo.value" alt="" decoding="async" referrerpolicy="no-referrer"
                  @error="markPreviewBroken(logo.value)">
                <img v-if="previewWordmark" class="site-brand-wordmark" :src="previewWordmark" :alt="form.title.trim() || 'Site'" decoding="async" referrerpolicy="no-referrer"
                  @error="markPreviewBroken(previewWordmark)">
                <strong v-else class="brand-preview-text">{{ form.title.trim() || "Fsu's Blog" }}</strong>
              </div>
            </div>
          </div>

          <div class="preview-card">
            <h3 class="preview-card-title">{{ t('admin.siteConfig.manifestPreview') }}</h3>
            <dl class="manifest-summary-list">
              <div>
                <dt>name</dt>
                <dd>{{ manifestPreviewName }}</dd>
              </div>
              <div>
                <dt>short_name</dt>
                <dd>{{ manifestPreviewShortName }}</dd>
              </div>
              <template v-for="({ fallback, manifestKey }, field) in manifestColors" :key="field">
                <div v-if="form[field].trim()">
                  <dt>{{ manifestKey }}</dt>
                  <dd class="manifest-swatch-val">
                    <span class="manifest-swatch" :style="{ backgroundColor: pickerColor(form[field], fallback) }" aria-hidden="true" />
                    <code>{{ form[field].trim() }}</code>
                  </dd>
                </div>
              </template>
            </dl>
            <p class="manifest-meta">{{ t('admin.siteConfig.manifestIconsCount', { count: String(manifestIconCount) }) }}</p>
            <a class="manifest-link" href="/manifest.webmanifest" target="_blank" rel="noopener">{{ t('admin.siteConfig.viewManifest') }}</a>
          </div>
        </aside>
      </div>

      <div v-else class="site-config-split">
        <div class="site-config-fields">
          <div class="config-toggle-block">
            <FsusCheckbox :model-value="form.complianceEnabled" :disabled="saving"
              @update:model-value="form.complianceEnabled = $event === true; confirmed = false; notice = ''">
              {{ t('admin.siteConfig.complianceEnabled') }}
            </FsusCheckbox>
          </div>

          <section class="config-fieldset">
            <h3 class="config-group-title">{{ t('admin.siteConfig.regionMode') }}</h3>
            <div>
              <FsusSegmentedControl
                :model-value="form.regionMode"
                :options="regionModeOptions"
                v-bind="({ 'aria-label': t('admin.siteConfig.regionMode') }) as HTMLAttributes"
                @update:model-value="value => { if (!saving) { form.regionMode = value === 'mainland-cn' ? 'mainland-cn' : 'global'; confirmed = false; notice = '' } }"
              />
            </div>
          </section>

          <section class="config-fieldset">
            <h3 class="config-group-title">{{ t('admin.siteConfig.copyrightGroup') }}</h3>
            <div class="config-grid-2">
              <AdminSiteConfigFields :fields="copyrightFields" :controls="fieldControls" />
            </div>
            <AdminSiteConfigFields :fields="copyrightTextFields" :controls="fieldControls" />
            <div class="config-grid-2">
              <AdminSiteConfigFields :fields="licenseFields" :controls="fieldControls" />
            </div>
          </section>

          <section v-if="form.regionMode === 'mainland-cn'" class="config-fieldset">
            <h3 class="config-group-title">{{ t('admin.siteConfig.cnGroup') }}</h3>
            <p class="config-hint">{{ t('admin.siteConfig.cnHint') }}</p>
            <div class="config-grid-2">
              <AdminSiteConfigFields :fields="registrationFields" :controls="fieldControls" />
            </div>
            <AdminSiteConfigFields :fields="policeBadgeFields" :controls="fieldControls" />
          </section>

          <section class="config-fieldset">
            <h3 class="config-group-title">{{ t('admin.siteConfig.operatorGroup') }}</h3>
            <div class="config-grid-2">
              <AdminSiteConfigFields :fields="operatorFields" :controls="fieldControls" />
            </div>
          </section>
        </div>

        <aside class="site-config-preview-col" :aria-label="t('admin.siteConfig.footerPreview')">
          <div class="preview-card">
            <h3 class="preview-card-title">{{ t('admin.siteConfig.footerPreview') }}</h3>
            <div class="footer-preview-box">
              <strong class="footer-preview-brand">{{ form.title.trim() || "Fsu's Blog" }}</strong>
              <p class="footer-preview-copyright">{{ previewCopyright }}</p>
              <p v-if="!form.complianceEnabled" class="footer-preview-note">{{ t('admin.siteConfig.footerPreviewDisabled') }}</p>
              <div v-else class="footer-preview-links">
                <span v-if="form.contentLicenseName.trim()">{{ form.contentLicenseName.trim() }}</span>
                <template v-if="form.regionMode === 'mainland-cn'">
                  <span v-if="form.icpRecordNumber.trim() && previewIcpUrl">{{ form.icpRecordNumber.trim() }}</span>
                  <span v-if="form.policeRecordNumber.trim() && previewPoliceUrl" class="site-police-link">
                    <img v-if="previewPoliceBadge" class="site-police-badge" :src="previewPoliceBadge" alt="" decoding="async" referrerpolicy="no-referrer"
                      @error="markPreviewBroken(previewPoliceBadge)">
                    <span>{{ form.policeRecordNumber.trim() }}</span>
                  </span>
                </template>
                <span v-if="form.operatorName.trim()">{{ form.operatorName.trim() }}</span>
                <span v-if="form.contactEmail.trim()">{{ form.contactEmail.trim() }}</span>
              </div>
            </div>
          </div>
        </aside>
      </div>

      <FsusFormSection class="site-config-commit" v-bind="({ 'data-fsus-density': 'compact' }) as HTMLAttributes">
        <div v-if="isDirty" class="site-config-dirty-row">
          <FsusTag tone="warning" size="sm">{{ t('admin.siteConfig.unsaved') }}</FsusTag>
        </div>
        <FsusCheckbox v-if="!stale" :model-value="confirmed" :disabled="saving || !isDirty" @update:model-value="confirmed = $event === true">
          {{ t('admin.siteConfig.confirmSave') }}
        </FsusCheckbox>
        <FsusInlineActions>
          <FsusButton v-if="!stale" native-type="submit" variant="primary" :loading="saving" :disabled="loading || saving || !isDirty || !confirmed">
            {{ t('admin.siteConfig.savePasskey') }}
          </FsusButton>
          <FsusButton v-if="isDirty && !stale" native-type="button" :disabled="loading || saving" @click="resetForm">
            {{ t('admin.siteConfig.discard') }}
          </FsusButton>
          <FsusButton v-if="stale" native-type="button" :loading="loading" @click="load">
            {{ t('admin.siteConfig.reload') }}
          </FsusButton>
        </FsusInlineActions>
      </FsusFormSection>
    </form>
  </FsusSettingsSection>
</template>

<style scoped lang="scss">
@use '../admin-surface' as surface;

.site-config-loading { @include surface.loading-stack; }
.site-config-form { display: grid; grid-template-columns: minmax(0, 1fr); gap: var(--fsus-space-4); min-inline-size: 0; }
.site-config-nav { display: block; max-inline-size: 100%; overflow-x: auto; white-space: nowrap; padding-block-end: 2px; }
.manifest-swatch-val { display: inline-flex; align-items: center; gap: var(--fsus-space-2); }
.site-config-split { display: grid; grid-template-columns: minmax(0, 1fr) minmax(240px, 21rem); gap: var(--fsus-space-6); align-items: start; }
.site-config-fields { display: grid; gap: var(--fsus-space-5); min-inline-size: 0; }
.config-fieldset { @include surface.flat-group; }
.config-group-title { @include surface.group-title; margin-block-end: var(--fsus-space-1); }
.config-grid-2 { display: grid; grid-template-columns: repeat(2, minmax(0, 1fr)); align-items: start; gap: var(--fsus-space-3) var(--fsus-space-4); }
.config-field { @include surface.field-stack; }
.config-field label, .config-readonly-label { @include surface.field-label; }
.config-hint { @include surface.field-hint; }
.config-error { @include surface.field-error; }
.config-origin-value { display: block; padding: var(--fsus-space-2) var(--fsus-space-3); border: 1px solid var(--fsus-color-border-lighter); border-radius: var(--fsus-radius-control); background: var(--fsus-color-fill-light); font-size: var(--fsus-typography-caption-md-size); color: var(--fsus-color-text-primary); overflow-wrap: anywhere; }
.config-color-row { display: flex; align-items: center; gap: var(--fsus-space-2); }
.config-toggle-block { padding-block: var(--fsus-space-1); }
.site-config-preview-col { display: grid; gap: var(--fsus-space-4); min-inline-size: 0; }
.preview-card { @include surface.data-region; }
.preview-card-title { @include surface.group-title; }
.search-preview-box { display: grid; gap: var(--fsus-space-1); }
.search-preview-url { margin: 0; font-size: var(--fsus-typography-caption-sm-size); color: var(--fsus-color-text-quiet); overflow-wrap: anywhere; }
.search-preview-title { margin: 0; font-size: var(--fsus-typography-body-lg-size); font-weight: var(--fsus-typography-weight-medium); color: var(--fsus-color-action-primary); overflow-wrap: anywhere; }
.search-preview-desc { margin: 0; font-size: var(--fsus-typography-caption-md-size); line-height: 1.5; color: var(--fsus-color-text-primary); display: -webkit-box; -webkit-line-clamp: 3; -webkit-box-orient: vertical; overflow: hidden; }
.search-preview-og { margin-block-start: var(--fsus-space-2); inline-size: 100%; max-block-size: 150px; object-fit: cover; border-radius: var(--fsus-radius-control); border: 1px solid var(--fsus-color-border-lighter); }
.brand-preview-strip { --fsusblog-preview-light-bg: #FFFFFF; --fsusblog-preview-light-ink: #0F0F11; --fsusblog-preview-dark-bg: #121214; --fsusblog-preview-dark-ink: #F0F0F4; display: grid; gap: var(--fsus-space-2); padding: var(--fsus-space-3); border-radius: var(--fsus-radius-control); border: 1px solid var(--fsus-color-border-lighter); }
.brand-preview-strip--light { background: var(--fsusblog-preview-light-bg); color: var(--fsusblog-preview-light-ink); }
.brand-preview-strip--dark { background: var(--fsusblog-preview-dark-bg); color: var(--fsusblog-preview-dark-ink); }
.brand-preview-tag { font-size: var(--fsus-typography-caption-sm-size); opacity: 0.72; }
.brand-preview-text { font-size: var(--fsus-typography-body-lg-size); font-weight: var(--fsus-typography-weight-bold); line-height: 1.25; }
.manifest-summary-list { display: grid; gap: var(--fsus-space-2); margin: 0; font-size: var(--fsus-typography-caption-md-size); }
.manifest-summary-list > div { display: flex; justify-content: space-between; align-items: center; gap: var(--fsus-space-2); }
.manifest-summary-list dt { color: var(--fsus-color-text-quiet); font-family: var(--fsus-typography-family-monospace, ui-monospace, monospace); font-size: var(--fsus-typography-caption-sm-size); }
.manifest-summary-list dd { margin: 0; color: var(--fsus-color-text-primary); text-align: end; overflow-wrap: anywhere; }
.manifest-swatch { inline-size: 14px; block-size: 14px; border-radius: var(--fsus-radius-control-small); border: 1px solid var(--fsus-color-border-subtle); flex-shrink: 0; }
.manifest-meta { margin: 0; font-size: var(--fsus-typography-caption-sm-size); color: var(--fsus-color-text-quiet); }
.manifest-link { font-size: var(--fsus-typography-caption-md-size); color: var(--fsus-color-action-primary); text-decoration: none; }
.manifest-link:hover, .manifest-link:focus-visible { text-decoration: underline; }
.footer-preview-box { display: grid; gap: var(--fsus-space-2); font-size: var(--fsus-typography-caption-md-size); color: var(--fsus-color-text-quiet); }
.footer-preview-brand { color: var(--fsus-color-text-primary); font-weight: var(--fsus-typography-weight-medium); }
.footer-preview-copyright, .footer-preview-note { margin: 0; line-height: 1.5; }
.footer-preview-note { font-size: var(--fsus-typography-caption-sm-size); }
.footer-preview-links { display: flex; flex-wrap: wrap; gap: var(--fsus-space-1) var(--fsus-space-3); font-size: var(--fsus-typography-caption-sm-size); }
.site-config-commit { padding-block-start: var(--fsus-space-3); border-block-start: 1px solid var(--fsus-color-border-lighter); }
.site-config-dirty-row { display: flex; align-items: center; }
@media (max-width: 900px) { .site-config-split { grid-template-columns: minmax(0, 1fr); } }
@media (max-width: 640px) { .config-grid-2 { grid-template-columns: minmax(0, 1fr); } }
</style>
