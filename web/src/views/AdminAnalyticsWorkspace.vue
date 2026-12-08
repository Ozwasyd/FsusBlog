<script setup lang="ts">
import type { HTMLAttributes } from 'vue'
import { computed, onMounted, ref, shallowRef, watch } from 'vue'
import { RouterLink } from 'vue-router'
import {
  FsusAlert, FsusButton, FsusDialog, FsusDistributionList, FsusEmptyState, FsusInlineActions,
  FsusKpiGroup, FsusProgress, FsusSegmentedControl, FsusSettingsSection, FsusSkeleton,
  FsusStatistic, FsusSwitch, FsusTable, FsusTag,
  type FsusSegmentOption, type FsusTableColumnDef,
} from '@ozwasyd/fsusui'
import { ApiError } from '../../contracts/aeds'
import type { AdminSession } from '../../contracts/admin-identity'
import {
  buildSiteTrafficCsv, readAdminSiteTraffic, readAdminSiteTrafficArticleDetail,
  type AdminSiteTraffic, type AdminSiteTrafficArticleDetail, type TrafficWindow,
} from '../../contracts/admin-site-traffic'
import { siteLocale, t, type MessageKey } from '../siteLocale'
import { useDelayedBusy } from '../delayedBusy'
import { isAdminSessionLost, useAdminRequests } from './adminSessionClear'
import {
  formatBrowserName, formatChannelName, formatCount, formatDeviceName,
  formatPeriodDelta, formatRatio, formatRegionName, formatSeriesLabel, formatShare,
} from './trafficFormatting'

const props = defineProps<{ session: AdminSession; sessionSignal: AbortSignal }>()
const emit = defineEmits<{ 'session-lost': [error: ApiError] }>()

type ChartMode = 'pv-uv' | 'compare' | 'reads'

const SERIES_PAGE_SIZE = 10
const CHART_W = 720
const CHART_H = 220
const PAD_L = 44
const PAD_R = 14
const PAD_T = 16
const PAD_B = 28

const windowKind = ref<TrafficWindow>('30d')
const includeBots = ref(false)
const chartMode = ref<ChartMode>('pv-uv')
const observation = shallowRef<AdminSiteTraffic>()
const busy = ref(false)
const refreshLoading = useDelayedBusy(() => busy.value)
const error = ref<MessageKey | ''>('')
const activeIndex = ref<number | null>(null)
const seriesPage = ref(1)

// Single-article drill-down modal state
const drilldownOpen = ref(false)
const drilldownArticleId = ref<number | null>(null)
const drilldownBusy = ref(false)
const drilldownError = ref<MessageKey | ''>('')
const drilldownDetail = shallowRef<AdminSiteTrafficArticleDetail>()
let drilldownAbort: AbortController | undefined

const windowOptions = computed<FsusSegmentOption[]>(() => [
  { value: '24h', label: t('admin.traffic.window.24h') },
  { value: '7d', label: t('admin.traffic.window.7d') },
  { value: '30d', label: t('admin.traffic.window.30d') },
  { value: '90d', label: t('admin.traffic.window.90d') },
])

const chartModeOptions = computed<FsusSegmentOption[]>(() => [
  { value: 'pv-uv', label: t('admin.traffic.chartModePvUv') },
  { value: 'compare', label: t('admin.traffic.chartModeCompare') },
  { value: 'reads', label: t('admin.traffic.chartModeReads') },
])

const regionNames = computed(() => new Intl.DisplayNames([siteLocale.value], { type: 'region' }))

const pvDelta = computed(() => observation.value
  ? formatPeriodDelta(observation.value.totalViews, observation.value.prevTotalViews) : null)
const uvDelta = computed(() => observation.value
  ? formatPeriodDelta(observation.value.totalUniqueVisitors, observation.value.prevUniqueVisitors) : null)
const readsDelta = computed(() => observation.value
  ? formatPeriodDelta(observation.value.verifiedReads, observation.value.prevVerifiedReads) : null)
const botsDelta = computed(() => observation.value
  ? formatPeriodDelta(observation.value.botViews, observation.value.prevBotViews) : null)

const pagesPerVisit = computed(() => {
  const obs = observation.value
  if (!obs || obs.totalUniqueVisitors <= 0) return '—'
  return formatRatio(obs.totalViews / obs.totalUniqueVisitors)
})

const series = computed(() => observation.value?.series ?? [])
const seriesHasData = computed(() => series.value.some(p =>
  p.views > 0 || p.uniqueVisitors > 0 || p.prevViews > 0 || p.verifiedReads > 0))

const plotWidth = CHART_W - PAD_L - PAD_R
const plotHeight = CHART_H - PAD_T - PAD_B

const chartMax = computed(() => {
  let maxVal = 1
  for (const pt of series.value) {
    if (chartMode.value === 'pv-uv') {
      maxVal = Math.max(maxVal, pt.views, pt.uniqueVisitors)
    } else if (chartMode.value === 'compare') {
      maxVal = Math.max(maxVal, pt.views, pt.prevViews)
    } else {
      maxVal = Math.max(maxVal, pt.verifiedReads)
    }
  }
  return maxVal
})

const yTicks = computed(() => {
  const top = chartMax.value
  return [
    { value: top, y: PAD_T },
    { value: Math.round(top / 2), y: PAD_T + plotHeight / 2 },
    { value: 0, y: PAD_T + plotHeight },
  ]
})

function xAt(index: number, count: number): number {
  if (count <= 1) return PAD_L + plotWidth / 2
  return PAD_L + (index * plotWidth) / (count - 1)
}

function yAt(value: number): number {
  return PAD_T + plotHeight - (Math.max(0, value) / chartMax.value) * plotHeight
}

const primaryValues = computed(() => series.value.map(pt =>
  chartMode.value === 'reads' ? pt.verifiedReads : pt.views))

const secondaryValues = computed(() => {
  if (chartMode.value === 'pv-uv') return series.value.map(pt => pt.uniqueVisitors)
  if (chartMode.value === 'compare') return series.value.map(pt => pt.prevViews)
  return []
})

const primaryPolyline = computed(() => primaryValues.value
  .map((val, idx, arr) => `${xAt(idx, arr.length).toFixed(1)},${yAt(val).toFixed(1)}`)
  .join(' '))

const primaryAreaPath = computed(() => {
  const vals = primaryValues.value
  if (!vals.length) return ''
  const coords = vals.map((val, idx) => `${xAt(idx, vals.length).toFixed(1)},${yAt(val).toFixed(1)}`)
  const firstX = xAt(0, vals.length).toFixed(1)
  const lastX = xAt(vals.length - 1, vals.length).toFixed(1)
  const baseY = (PAD_T + plotHeight).toFixed(1)
  return `M ${firstX},${baseY} L ${coords.join(' L ')} L ${lastX},${baseY} Z`
})

const secondaryPolyline = computed(() => secondaryValues.value
  .map((val, idx, arr) => `${xAt(idx, arr.length).toFixed(1)},${yAt(val).toFixed(1)}`)
  .join(' '))

const activePoint = computed(() => {
  if (activeIndex.value === null) return null
  return series.value[activeIndex.value] ?? null
})

const xAxisLabels = computed(() => {
  const pts = series.value
  if (!pts.length) return []
  const indices = pts.length <= 4
    ? pts.map((_, i) => i)
    : [0, Math.floor((pts.length - 1) / 3), Math.floor(((pts.length - 1) * 2) / 3), pts.length - 1]
  return [...new Set(indices)].map(idx => ({
    idx,
    x: xAt(idx, pts.length),
    text: formatSeriesLabel(pts[idx]!.label, true),
  }))
})

function onChartPointerMove(ev: PointerEvent) {
  const target = ev.currentTarget as SVGSVGElement | null
  if (!target || !series.value.length) return
  const rect = target.getBoundingClientRect()
  if (rect.width <= 0) return
  const relX = ((ev.clientX - rect.left) / rect.width) * CHART_W
  const clamped = Math.max(0, Math.min(plotWidth, relX - PAD_L))
  const idx = series.value.length <= 1
    ? 0
    : Math.round((clamped / plotWidth) * (series.value.length - 1))
  activeIndex.value = Math.max(0, Math.min(series.value.length - 1, idx))
}

function onChartKeydown(ev: KeyboardEvent) {
  const n = series.value.length
  if (!n) return
  if (ev.key === 'ArrowRight') {
    ev.preventDefault()
    activeIndex.value = activeIndex.value === null ? 0 : Math.min(n - 1, activeIndex.value + 1)
  } else if (ev.key === 'ArrowLeft') {
    ev.preventDefault()
    activeIndex.value = activeIndex.value === null ? n - 1 : Math.max(0, activeIndex.value - 1)
  } else if (ev.key === 'Home') {
    ev.preventDefault()
    activeIndex.value = 0
  } else if (ev.key === 'End') {
    ev.preventDefault()
    activeIndex.value = n - 1
  } else if (ev.key === 'Escape') {
    activeIndex.value = null
  }
}

// Reversed series table with pagination
const reversedSeries = computed(() => [...series.value].reverse())
const seriesPageCount = computed(() => Math.max(1, Math.ceil(reversedSeries.value.length / SERIES_PAGE_SIZE)))
const currentSeriesPage = computed(() => Math.min(Math.max(1, seriesPage.value), seriesPageCount.value))
const pagedSeries = computed(() => {
  const start = (currentSeriesPage.value - 1) * SERIES_PAGE_SIZE
  return reversedSeries.value.slice(start, start + SERIES_PAGE_SIZE)
})

const seriesColumns = computed<FsusTableColumnDef[]>(() => [
  { key: 'label', prop: 'label', label: t('admin.traffic.date'), minWidth: 140 },
  { key: 'views', prop: 'views', label: t('admin.traffic.views'), minWidth: 80, align: 'right' },
  { key: 'uniqueVisitors', prop: 'uniqueVisitors', label: 'UV', minWidth: 70, align: 'right' },
  { key: 'prevViews', prop: 'prevViews', label: t('admin.traffic.prevViews'), minWidth: 90, align: 'right' },
  { key: 'verifiedReads', prop: 'verifiedReads', label: t('admin.traffic.verifiedReads'), minWidth: 110, align: 'right' },
])

// Dimension totals & derived breakdowns
const regions = computed(() => observation.value?.regions ?? [])
const regionTotal = computed(() => regions.value.reduce((s, r) => s + r.views, 0))
const regionPeak = computed(() => Math.max(1, ...regions.value.map(r => r.views)))

const topPaths = computed(() => [...(observation.value?.topPaths ?? [])])
const pathColumns = computed<FsusTableColumnDef[]>(() => [
  { key: 'page', prop: 'path', label: t('admin.traffic.page'), minWidth: 200 },
  { key: 'views', prop: 'views', label: t('admin.traffic.views'), minWidth: 80, align: 'right' },
  { key: 'verifiedReads', prop: 'verifiedReads', label: t('admin.traffic.verifiedReads'), minWidth: 110, align: 'right' },
  { key: 'actions', prop: 'articleId', label: '', minWidth: 78, align: 'right' },
])

const channels = computed(() => observation.value?.channels ?? [])
const channelTotal = computed(() => channels.value.reduce((s, c) => s + c.views, 0))

const referrers = computed(() => (observation.value?.referrers ?? []).filter(r => r.channel !== 3))
const referrerTotal = computed(() => referrers.value.reduce((s, r) => s + r.views, 0))
const referrerPeak = computed(() => Math.max(1, ...referrers.value.map(r => r.views)))

const feedReferrers = computed(() => (observation.value?.referrers ?? []).filter(r => r.channel === 3))
const feedRefTotal = computed(() => feedReferrers.value.reduce((s, r) => s + r.views, 0))
const feedRefPeak = computed(() => Math.max(1, ...feedReferrers.value.map(r => r.views)))

const devices = computed(() => observation.value?.devices ?? [])
const deviceTotal = computed(() => devices.value.reduce((s, d) => s + d.views, 0))
const devicePeak = computed(() => Math.max(1, ...devices.value.map(d => d.views)))

const humanBrowsers = computed(() => (observation.value?.browsers ?? []).filter(b => !b.isBot))
const humanBrowserTotal = computed(() => humanBrowsers.value.reduce((s, b) => s + b.views, 0))
const humanBrowserPeak = computed(() => Math.max(1, ...humanBrowsers.value.map(b => b.views)))

const botBrowsers = computed(() => (observation.value?.browsers ?? []).filter(b => b.isBot))
const botBrowserTotal = computed(() => botBrowsers.value.reduce((s, b) => s + b.views, 0))
const botBrowserPeak = computed(() => Math.max(1, ...botBrowsers.value.map(b => b.views)))

function buildDwellRows(dwell: AdminSiteTraffic['dwell']) {
  const items = [
    { key: 'under20', label: t('admin.traffic.dwellUnder20'), count: dwell.under20s },
    { key: '20to60', label: t('admin.traffic.dwell20To60'), count: dwell.from20To60s },
    { key: '60to180', label: t('admin.traffic.dwell60To180'), count: dwell.from60To180s },
    { key: 'over180', label: t('admin.traffic.dwellOver180'), count: dwell.over180s },
  ]
  const total = items.reduce((s, x) => s + x.count, 0)
  const deep = dwell.from60To180s + dwell.over180s
  return { items, total, deepRate: formatShare(deep, total) }
}

const siteDwell = computed(() => observation.value
  ? buildDwellRows(observation.value.dwell)
  : { items: [], total: 0, deepRate: '0%' })

const articleDwell = computed(() => drilldownDetail.value
  ? buildDwellRows(drilldownDetail.value.dwell)
  : { items: [], total: 0, deepRate: '0%' })

const articleSeriesPeak = computed(() => Math.max(1, ...(drilldownDetail.value?.points.map(p => p.reads) ?? [1])))
const articleSeriesPolyline = computed(() => {
  const pts = drilldownDetail.value?.points ?? []
  if (!pts.length) return ''
  return pts.map((p, i) => {
    const x = pts.length === 1 ? 260 : 12 + (i * 496) / (pts.length - 1)
    const y = 104 - (p.reads / articleSeriesPeak.value) * 88
    return `${x.toFixed(1)},${y.toFixed(1)}`
  }).join(' ')
})

const articleHourPeak = computed(() => Math.max(1, ...(drilldownDetail.value?.hourOfDay ?? [1])))
const articleRegions = computed(() => drilldownDetail.value?.regions ?? [])
const articleRegionTotal = computed(() => articleRegions.value.reduce((s, r) => s + r.views, 0))
const articleRegionPeak = computed(() => Math.max(1, ...articleRegions.value.map(r => r.views)))

const requests = useAdminRequests(() => [props.session, props.sessionSignal] as const, () => {
  observation.value = undefined
  busy.value = false
  error.value = ''
  activeIndex.value = null
  seriesPage.value = 1
  closeDrilldown()
})

async function load() {
  if (props.sessionSignal.aborted) return
  const req = requests.start()
  busy.value = true
  error.value = ''
  try {
    const result = await readAdminSiteTraffic(props.session, {
      window: windowKind.value,
      includeBots: includeBots.value,
    }, req.signal)
    if (!req.signal.aborted && req.isCurrent()) {
      observation.value = result
      activeIndex.value = null
      seriesPage.value = 1
    }
  } catch (cause) {
    if (req.signal.aborted) return
    observation.value = undefined
    if (isAdminSessionLost(cause)) emit('session-lost', cause)
    else error.value = 'admin.traffic.failed'
  } finally {
    if (req.finish()) busy.value = false
  }
}

async function openArticleDrilldown(articleId: number) {
  if (articleId <= 0 || props.sessionSignal.aborted) return
  drilldownAbort?.abort()
  drilldownAbort = new AbortController()
  const signal = drilldownAbort.signal
  drilldownArticleId.value = articleId
  drilldownOpen.value = true
  drilldownBusy.value = true
  drilldownError.value = ''
  drilldownDetail.value = undefined
  try {
    const detail = await readAdminSiteTrafficArticleDetail(
      props.session,
      articleId,
      { window: windowKind.value, includeBots: includeBots.value },
      signal,
    )
    if (!signal.aborted) {
      drilldownDetail.value = detail
    }
  } catch (cause) {
    if (signal.aborted) return
    if (isAdminSessionLost(cause)) {
      closeDrilldown()
      emit('session-lost', cause)
    } else {
      drilldownError.value = 'admin.traffic.articleDetailFailed'
    }
  } finally {
    if (!signal.aborted) drilldownBusy.value = false
  }
}

function closeDrilldown() {
  drilldownAbort?.abort()
  drilldownAbort = undefined
  drilldownOpen.value = false
  drilldownBusy.value = false
}

function exportCsv() {
  if (!observation.value || !observation.value.enabled) return
  const csv = buildSiteTrafficCsv(observation.value)
  const blob = new Blob([csv], { type: 'text/csv;charset=utf-8' })
  const url = URL.createObjectURL(blob)
  const a = document.createElement('a')
  const stamp = new Date().toISOString().slice(0, 10)
  a.href = url
  a.download = `fsusblog-traffic-${observation.value.window}-${stamp}.csv`
  document.body.appendChild(a)
  a.click()
  a.remove()
  setTimeout(() => URL.revokeObjectURL(url), 1000)
}

watch([windowKind, includeBots], () => {
  void load()
})

onMounted(() => { void load() })
</script>

<template>
  <FsusSettingsSection class="analytics-workspace" v-bind="{ 'aria-busy': busy, 'aria-labelledby': 'admin-analytics-heading' }">
    <header class="analytics-header">
      <div class="analytics-title-group">
        <h2 id="admin-analytics-heading">{{ t('admin.traffic.analyticsTitle') }}</h2>
        <p v-if="observation" class="analytics-privacy-note">
          {{ t('admin.traffic.privacyNote', { hourly: observation.hourlyRetentionDays, daily: observation.retentionDays }) }}
        </p>
      </div>
      <div class="analytics-toolbar">
        <FsusSegmentedControl
          :model-value="windowKind"
          :options="windowOptions"
          v-bind="({ 'aria-label': t('admin.traffic.windowLabel') }) as HTMLAttributes"
          @update:model-value="value => windowKind = (value as TrafficWindow)"
        />
        <label class="analytics-bot-toggle">
          <FsusSwitch
            :model-value="includeBots"
            :disabled="busy"
            size="sm"
            @update:model-value="value => includeBots = Boolean(value)"
          />
          <span>{{ t('admin.traffic.includeBots') }}</span>
        </label>
        <FsusInlineActions>
          <FsusButton size="sm" :disabled="!observation?.enabled || busy" @click="exportCsv">
            {{ t('admin.traffic.exportCsv') }}
          </FsusButton>
          <FsusButton size="sm" :loading="refreshLoading" @click="load">
            {{ t('admin.traffic.refresh') }}
          </FsusButton>
        </FsusInlineActions>
      </div>
    </header>

    <div v-if="busy && !observation" class="analytics-loading" role="status">
      <p>{{ t('admin.traffic.loading') }}</p>
      <FsusSkeleton :rows="6" />
    </div>
    <FsusAlert v-else-if="error" :title="t(error)" tone="danger" :closable="false" />
    <FsusEmptyState
      v-else-if="observation && !observation.enabled"
      :title="t('admin.traffic.disabled')"
      :description="t('admin.traffic.disabledHint')"
      role="status"
    />
    <template v-else-if="observation">
      <!-- 1. KPI Strip -->
      <FsusKpiGroup class="analytics-kpis">
        <div class="analytics-kpi-cell">
          <FsusStatistic :title="t('admin.traffic.total')" :value="formatCount(observation.totalViews)" />
          <p v-if="pvDelta" class="analytics-kpi-meta">
            <span class="analytics-delta" :class="`analytics-delta--${pvDelta.tone}`">{{ pvDelta.text }}</span>
            <span class="analytics-kpi-sub">{{ t('admin.traffic.prevPeriod') }} {{ formatCount(observation.prevTotalViews) }}</span>
          </p>
        </div>
        <div class="analytics-kpi-cell">
          <FsusStatistic
            :title="windowKind === '24h' ? t('admin.traffic.uniqueVisitors') : t('admin.traffic.avgDailyUv')"
            :value="formatCount(windowKind === '24h' ? observation.totalUniqueVisitors : observation.avgDailyUniqueVisitors)"
          />
          <p class="analytics-kpi-meta">
            <span v-if="uvDelta" class="analytics-delta" :class="`analytics-delta--${uvDelta.tone}`">{{ uvDelta.text }}</span>
            <span v-if="windowKind !== '24h'" class="analytics-kpi-sub">{{ t('admin.traffic.uniqueVisitorsSub', { total: formatCount(observation.totalUniqueVisitors) }) }}</span>
          </p>
        </div>
        <div class="analytics-kpi-cell">
          <FsusStatistic :title="t('admin.traffic.pagesPerVisit')" :value="pagesPerVisit" />
        </div>
        <div class="analytics-kpi-cell">
          <FsusStatistic :title="t('admin.traffic.verifiedReads')" :value="formatCount(observation.verifiedReads)" />
          <p v-if="readsDelta" class="analytics-kpi-meta">
            <span class="analytics-delta" :class="`analytics-delta--${readsDelta.tone}`">{{ readsDelta.text }}</span>
            <span class="analytics-kpi-sub">{{ t('admin.traffic.prevPeriod') }} {{ formatCount(observation.prevVerifiedReads) }}</span>
          </p>
        </div>
        <div class="analytics-kpi-cell">
          <FsusStatistic :title="t('admin.traffic.botFeedTotal')" :value="formatCount(observation.botViews)" />
          <p class="analytics-kpi-meta">
            <span v-if="botsDelta" class="analytics-delta" :class="`analytics-delta--${botsDelta.tone}`">{{ botsDelta.text }}</span>
            <span class="analytics-kpi-sub">{{ t('admin.traffic.feedViewsSub', { count: formatCount(observation.feedViews) }) }}</span>
          </p>
        </div>
      </FsusKpiGroup>

      <!-- 2. Interactive Primary Trend Chart -->
      <section class="analytics-panel analytics-trend-panel" aria-labelledby="analytics-trend-heading">
        <div class="analytics-panel-header">
          <div class="analytics-trend-title">
            <h3 id="analytics-trend-heading">{{ t('admin.traffic.trend') }}</h3>
            <div class="analytics-legend" aria-hidden="true">
              <span class="legend-item"><i class="legend-swatch legend-swatch--primary" />{{ chartMode === 'reads' ? t('admin.traffic.verifiedReads') : 'PV' }}</span>
              <span v-if="chartMode === 'pv-uv'" class="legend-item"><i class="legend-swatch legend-swatch--secondary" />UV</span>
              <span v-else-if="chartMode === 'compare'" class="legend-item"><i class="legend-swatch legend-swatch--compare" />{{ t('admin.traffic.prevViews') }}</span>
            </div>
          </div>
          <FsusSegmentedControl
            :model-value="chartMode"
            :options="chartModeOptions"
            v-bind="({ 'aria-label': t('admin.traffic.chartModeLabel') }) as HTMLAttributes"
            @update:model-value="value => chartMode = (value as ChartMode)"
          />
        </div>

        <FsusEmptyState v-if="!seriesHasData" :title="t('admin.traffic.empty')" role="status" />
        <figure v-else class="analytics-figure">
          <figcaption class="analytics-readout" aria-live="polite">
            <template v-if="activePoint">
              <strong class="analytics-readout-time">{{ formatSeriesLabel(activePoint.label) }}</strong>
              <span>PV: <strong>{{ formatCount(activePoint.views) }}</strong></span>
              <span>UV: <strong>{{ formatCount(activePoint.uniqueVisitors) }}</strong></span>
              <span>{{ t('admin.traffic.prevViews') }}: <strong>{{ formatCount(activePoint.prevViews) }}</strong></span>
              <span>{{ t('admin.traffic.verifiedReads') }}: <strong>{{ formatCount(activePoint.verifiedReads) }}</strong></span>
            </template>
            <span v-else class="analytics-readout-hint">{{ t('admin.traffic.readoutHint') }}</span>
          </figcaption>

          <svg
            class="analytics-svg"
            :viewBox="`0 0 ${CHART_W} ${CHART_H}`"
            role="img"
            tabindex="0"
            :aria-label="t('admin.traffic.chart')"
            @pointermove="onChartPointerMove"
            @pointerleave="activeIndex = null"
            @keydown="onChartKeydown"
          >
            <!-- Horizontal gridlines & Y ticks -->
            <g v-for="tick in yTicks" :key="tick.y">
              <line :x1="PAD_L" :y1="tick.y" :x2="CHART_W - PAD_R" :y2="tick.y" class="chart-grid" />
              <text :x="PAD_L - 8" :y="tick.y + 4" text-anchor="end" class="chart-axis-text">{{ formatCount(tick.value) }}</text>
            </g>

            <!-- Soft area fill under primary curve -->
            <path v-if="primaryAreaPath" :d="primaryAreaPath" class="chart-area" />

            <!-- Secondary comparison / UV line -->
            <polyline
              v-if="secondaryPolyline"
              :points="secondaryPolyline"
              :class="chartMode === 'compare' ? 'chart-line-compare' : 'chart-line-secondary'"
            />

            <!-- Primary line -->
            <polyline v-if="primaryPolyline" :points="primaryPolyline" class="chart-line-primary" />

            <!-- Active crosshair & markers -->
            <g v-if="activeIndex !== null && series[activeIndex]">
              <line
                :x1="xAt(activeIndex, series.length)"
                :y1="PAD_T"
                :x2="xAt(activeIndex, series.length)"
                :y2="PAD_T + plotHeight"
                class="chart-crosshair"
              />
              <circle
                :cx="xAt(activeIndex, series.length)"
                :cy="yAt(primaryValues[activeIndex] ?? 0)"
                r="4"
                class="chart-dot-primary"
              />
              <circle
                v-if="secondaryValues.length"
                :cx="xAt(activeIndex, series.length)"
                :cy="yAt(secondaryValues[activeIndex] ?? 0)"
                r="3.5"
                :class="chartMode === 'compare' ? 'chart-dot-compare' : 'chart-dot-secondary'"
              />
            </g>

            <!-- X-axis labels -->
            <text
              v-for="lbl in xAxisLabels"
              :key="lbl.idx"
              :x="lbl.x"
              :y="CHART_H - 6"
              :text-anchor="lbl.idx === 0 ? 'start' : lbl.idx === series.length - 1 ? 'end' : 'middle'"
              class="chart-axis-text"
            >
              {{ lbl.text }}
            </text>
          </svg>
        </figure>

        <!-- Accessible tabular data alternative -->
        <details v-if="series.length" class="analytics-details">
          <summary>{{ t('admin.traffic.dailyData') }}</summary>
          <FsusTable :data="pagedSeries" :columns="seriesColumns" row-key="label" border stripe>
            <template #cell-label="{ row }">{{ formatSeriesLabel(row.label) }}</template>
            <template #cell-views="{ row }">{{ formatCount(row.views) }}</template>
            <template #cell-uniqueVisitors="{ row }">{{ formatCount(row.uniqueVisitors) }}</template>
            <template #cell-prevViews="{ row }">{{ formatCount(row.prevViews) }}</template>
            <template #cell-verifiedReads="{ row }">{{ formatCount(row.verifiedReads) }}</template>
          </FsusTable>
          <FsusInlineActions
            v-if="seriesPageCount > 1"
            class="analytics-pagination"
            v-bind="({ role: 'group', 'aria-label': t('admin.traffic.dailyPagination') }) as HTMLAttributes"
          >
            <span class="analytics-page-status" role="status">
              {{ t('admin.traffic.dailyPageSummary', { page: currentSeriesPage, total: seriesPageCount }) }}
            </span>
            <FsusButton size="sm" native-type="button" :disabled="currentSeriesPage <= 1" @click="seriesPage = currentSeriesPage - 1">
              {{ t('reading.previous') }}
            </FsusButton>
            <FsusButton size="sm" native-type="button" :disabled="currentSeriesPage >= seriesPageCount" @click="seriesPage = currentSeriesPage + 1">
              {{ t('reading.next') }}
            </FsusButton>
          </FsusInlineActions>
        </details>
      </section>

      <!-- 3. Top Content (Full-Width Tabular on Desktop) -->
      <section class="analytics-panel" aria-labelledby="analytics-content-heading">
        <h3 id="analytics-content-heading">{{ t('admin.traffic.content') }}</h3>
        <FsusEmptyState v-if="!topPaths.length" :title="t('admin.traffic.contentEmpty')" role="status" />
        <FsusTable v-else :data="topPaths" :columns="pathColumns" row-key="path" border stripe>
          <template #cell-page="{ row }">
            <div class="analytics-path-cell">
              <span v-if="row.title" class="analytics-path-title">{{ row.title }}</span>
              <code class="analytics-path-code">{{ row.path }}</code>
            </div>
          </template>
          <template #cell-views="{ row }">{{ formatCount(row.views) }}</template>
          <template #cell-verifiedReads="{ row }">
            {{ row.articleId > 0 ? formatCount(row.verifiedReads) : '—' }}
          </template>
          <template #cell-actions="{ row }">
            <FsusButton
              v-if="row.articleId > 0"
              size="sm"
              variant="ghost"
              native-type="button"
              @click="openArticleDrilldown(row.articleId)"
            >
              {{ t('admin.traffic.articleDrilldown') }}
            </FsusButton>
          </template>
        </FsusTable>
      </section>

      <!-- 4. Reading Dwell Depth & Regions -->
      <div class="analytics-grid">
        <section class="analytics-panel" aria-labelledby="analytics-dwell-heading">
          <div class="analytics-panel-header">
            <h3 id="analytics-dwell-heading">{{ t('admin.traffic.dwell') }}</h3>
            <FsusTag v-if="siteDwell.total > 0" size="sm">
              {{ t('admin.traffic.deepReadRate') }}: {{ siteDwell.deepRate }}
            </FsusTag>
          </div>
          <FsusEmptyState v-if="siteDwell.total === 0" :title="t('admin.traffic.dwellEmpty')" role="status" />
          <FsusDistributionList v-else>
            <div v-for="bucket in siteDwell.items" :key="bucket.key" class="analytics-bar-row">
              <div class="analytics-bar-meta">
                <span>{{ bucket.label }}</span>
                <span>{{ formatCount(bucket.count) }} · {{ formatShare(bucket.count, siteDwell.total) }}</span>
              </div>
              <FsusProgress
                :percentage="siteDwell.total > 0 ? (bucket.count / siteDwell.total) * 100 : 0"
                :show-text="false"
                :aria-label="bucket.label"
              />
            </div>
          </FsusDistributionList>
        </section>

        <section class="analytics-panel" aria-labelledby="analytics-regions-heading">
          <h3 id="analytics-regions-heading">{{ t('admin.traffic.regions') }}</h3>
          <FsusEmptyState v-if="!observation.regionsConfigured" :title="t('admin.traffic.regionsUnconfigured')" role="status" />
          <FsusEmptyState v-else-if="!regions.length" :title="t('admin.traffic.regionsEmpty')" role="status" />
          <FsusDistributionList v-else>
            <div v-for="row in regions" :key="row.region" class="analytics-bar-row">
              <div class="analytics-bar-meta">
                <span>{{ formatRegionName(row.region, regionNames) }}</span>
                <span>{{ formatCount(row.views) }} · {{ formatShare(row.views, regionTotal) }}</span>
              </div>
              <FsusProgress
                :percentage="(row.views / regionPeak) * 100"
                :show-text="false"
                :aria-label="formatRegionName(row.region, regionNames)"
              />
            </div>
          </FsusDistributionList>
        </section>
      </div>

      <!-- 5. Acquisition Referrers & Clients -->
      <div class="analytics-grid">
        <section class="analytics-panel" aria-labelledby="analytics-referrers-heading">
          <h3 id="analytics-referrers-heading">{{ t('admin.traffic.referrers') }}</h3>
          <FsusEmptyState v-if="!channels.length && !referrers.length" :title="t('admin.traffic.referrersEmpty')" role="status" />
          <template v-else>
            <div v-if="channels.length" class="analytics-channel-strip">
              <div v-for="ch in channels" :key="ch.channel" class="analytics-channel-chip">
                <span class="analytics-channel-name">{{ formatChannelName(ch.channel) }}</span>
                <strong class="analytics-channel-val">{{ formatCount(ch.views) }} ({{ formatShare(ch.views, channelTotal) }})</strong>
              </div>
            </div>
            <FsusDistributionList v-if="referrers.length">
              <div v-for="row in referrers" :key="`${row.channel}:${row.domain}`" class="analytics-bar-row">
                <div class="analytics-bar-meta">
                  <span class="analytics-bar-label">
                    <span>{{ row.domain === 'direct' ? formatChannelName(0) : row.domain }}</span>
                    <FsusTag v-if="row.domain !== 'direct'" size="sm">{{ formatChannelName(row.channel) }}</FsusTag>
                  </span>
                  <span>{{ formatCount(row.views) }} · {{ formatShare(row.views, referrerTotal) }}</span>
                </div>
                <FsusProgress
                  :percentage="(row.views / referrerPeak) * 100"
                  :show-text="false"
                  :aria-label="row.domain"
                />
              </div>
            </FsusDistributionList>
          </template>
        </section>

        <section class="analytics-panel" aria-labelledby="analytics-clients-heading">
          <h3 id="analytics-clients-heading">{{ t('admin.traffic.clients') }}</h3>
          <FsusEmptyState v-if="!devices.length && !humanBrowsers.length" :title="t('admin.traffic.clientsEmpty')" role="status" />
          <div v-else class="analytics-subgrid">
            <div v-if="devices.length" class="analytics-subblock">
              <h4>{{ t('admin.traffic.devices') }}</h4>
              <FsusDistributionList>
                <div v-for="d in devices" :key="d.device" class="analytics-bar-row">
                  <div class="analytics-bar-meta">
                    <span>{{ formatDeviceName(d.device) }}</span>
                    <span>{{ formatCount(d.views) }} · {{ formatShare(d.views, deviceTotal) }}</span>
                  </div>
                  <FsusProgress :percentage="(d.views / devicePeak) * 100" :show-text="false" :aria-label="formatDeviceName(d.device)" />
                </div>
              </FsusDistributionList>
            </div>
            <div v-if="humanBrowsers.length" class="analytics-subblock">
              <h4>{{ t('admin.traffic.browsers') }}</h4>
              <FsusDistributionList>
                <div v-for="b in humanBrowsers" :key="b.browser" class="analytics-bar-row">
                  <div class="analytics-bar-meta">
                    <span>{{ formatBrowserName(b.browser) }}</span>
                    <span>{{ formatCount(b.views) }} · {{ formatShare(b.views, humanBrowserTotal) }}</span>
                  </div>
                  <FsusProgress :percentage="(b.views / humanBrowserPeak) * 100" :show-text="false" :aria-label="formatBrowserName(b.browser)" />
                </div>
              </FsusDistributionList>
            </div>
          </div>
        </section>
      </div>

      <!-- 6. Crawlers & Feed Readers -->
      <section class="analytics-panel" aria-labelledby="analytics-bots-heading">
        <h3 id="analytics-bots-heading">{{ t('admin.traffic.bots') }}</h3>
        <FsusEmptyState v-if="!botBrowsers.length && !feedReferrers.length" :title="t('admin.traffic.botsEmpty')" role="status" />
        <div v-else class="analytics-grid">
          <div v-if="botBrowsers.length" class="analytics-subblock">
            <FsusDistributionList>
              <div v-for="b in botBrowsers" :key="`bot-${b.browser}`" class="analytics-bar-row">
                <div class="analytics-bar-meta">
                  <span>{{ formatBrowserName(b.browser) }}</span>
                  <span>{{ formatCount(b.views) }} · {{ formatShare(b.views, botBrowserTotal) }}</span>
                </div>
                <FsusProgress :percentage="(b.views / botBrowserPeak) * 100" :show-text="false" :aria-label="formatBrowserName(b.browser)" />
              </div>
            </FsusDistributionList>
          </div>
          <div v-if="feedReferrers.length" class="analytics-subblock">
            <h4>{{ t('admin.traffic.feedBreakdown') }}</h4>
            <FsusDistributionList>
              <div v-for="f in feedReferrers" :key="`feed-${f.domain}`" class="analytics-bar-row">
                <div class="analytics-bar-meta">
                  <span>{{ f.domain.toUpperCase() }}</span>
                  <span>{{ formatCount(f.views) }} · {{ formatShare(f.views, feedRefTotal) }}</span>
                </div>
                <FsusProgress :percentage="(f.views / feedRefPeak) * 100" :show-text="false" :aria-label="f.domain" />
              </div>
            </FsusDistributionList>
          </div>
        </div>
      </section>
    </template>

    <!-- Single-Article Reading Depth Drill-Down Dialog -->
    <FsusDialog
      :open="drilldownOpen"
      :title="drilldownDetail?.title || t('admin.traffic.articleDetailTitle')"
      width="min(42rem, calc(100vw - 2rem))"
      @update:open="open => { if (!open) closeDrilldown() }"
    >
      <div class="drilldown-body">
        <div v-if="drilldownBusy" class="analytics-loading" role="status">
          <p>{{ t('admin.traffic.articleDetailLoading') }}</p>
          <FsusSkeleton :rows="4" />
        </div>
        <FsusAlert v-else-if="drilldownError" :title="t(drilldownError)" tone="danger" :closable="false" />
        <template v-else-if="drilldownDetail">
          <FsusKpiGroup>
            <FsusStatistic :title="t('admin.traffic.articleAllTime')" :value="formatCount(drilldownDetail.totalAllTimeReads)" />
            <FsusStatistic :title="t('admin.traffic.articleWindowViews')" :value="formatCount(drilldownDetail.windowViews)" />
            <FsusStatistic :title="t('admin.traffic.articleWindowReads')" :value="formatCount(drilldownDetail.windowVerifiedReads)" />
          </FsusKpiGroup>

          <section class="drilldown-section">
            <div class="analytics-panel-header">
              <h4>{{ t('admin.traffic.dwell') }}</h4>
              <FsusTag v-if="articleDwell.total > 0" size="sm">
                {{ t('admin.traffic.deepReadRate') }}: {{ articleDwell.deepRate }}
              </FsusTag>
            </div>
            <FsusEmptyState v-if="articleDwell.total === 0" :title="t('admin.traffic.dwellEmpty')" role="status" />
            <FsusDistributionList v-else>
              <div v-for="bucket in articleDwell.items" :key="bucket.key" class="analytics-bar-row">
                <div class="analytics-bar-meta">
                  <span>{{ bucket.label }}</span>
                  <span>{{ formatCount(bucket.count) }} · {{ formatShare(bucket.count, articleDwell.total) }}</span>
                </div>
                <FsusProgress
                  :percentage="(bucket.count / articleDwell.total) * 100"
                  :show-text="false"
                  :aria-label="bucket.label"
                />
              </div>
            </FsusDistributionList>
          </section>

          <section class="drilldown-section" aria-labelledby="drilldown-regions-heading">
            <h4 id="drilldown-regions-heading">{{ t('admin.traffic.regions') }}</h4>
            <FsusEmptyState v-if="!drilldownDetail.regionsConfigured" :title="t('admin.traffic.regionsUnconfigured')" role="status" />
            <FsusEmptyState v-else-if="!articleRegions.length" :title="t('admin.traffic.regionsEmpty')" role="status" />
            <FsusDistributionList v-else>
              <div v-for="row in articleRegions" :key="row.region" class="analytics-bar-row">
                <div class="analytics-bar-meta">
                  <span>{{ formatRegionName(row.region, regionNames) }}</span>
                  <span>{{ formatCount(row.views) }} · {{ formatShare(row.views, articleRegionTotal) }}</span>
                </div>
                <FsusProgress
                  :percentage="(row.views / articleRegionPeak) * 100"
                  :show-text="false"
                  :aria-label="formatRegionName(row.region, regionNames)"
                />
              </div>
            </FsusDistributionList>
          </section>

          <section v-if="drilldownDetail.points.length" class="drilldown-section">
            <h4>{{ t('admin.traffic.articleTrend') }}</h4>
            <svg class="analytics-svg" viewBox="0 0 520 120" role="img" :aria-label="t('admin.traffic.articleTrend')">
              <line x1="12" y1="104" x2="508" y2="104" class="chart-grid" />
              <polyline :points="articleSeriesPolyline" class="chart-line-primary" />
            </svg>
            <p class="drilldown-range">
              <span>{{ formatSeriesLabel(drilldownDetail.points[0]!.label, true) }}</span>
              <span>{{ formatSeriesLabel(drilldownDetail.points.at(-1)!.label, true) }}</span>
            </p>
          </section>

          <section class="drilldown-section">
            <h4>{{ t('admin.traffic.articleHourlyActivity') }}</h4>
            <div class="hour-bars" role="img" :aria-label="t('admin.traffic.articleHourlyActivity')">
              <div v-for="(cnt, hr) in drilldownDetail.hourOfDay" :key="hr" class="hour-bar-col">
                <div
                  class="hour-bar-fill"
                  :style="{ blockSize: `${Math.max(cnt > 0 ? 8 : 2, (cnt / articleHourPeak) * 100)}%` }"
                  :title="`${String(hr).padStart(2, '0')}:00 UTC · ${formatCount(cnt)}`"
                />
                <span v-if="hr % 4 === 0" class="hour-bar-label">{{ String(hr).padStart(2, '0') }}</span>
              </div>
            </div>
          </section>
        </template>
      </div>
      <template #footer>
        <FsusInlineActions>
          <RouterLink v-if="drilldownArticleId" class="traffic-full-link" :to="`/article/${drilldownArticleId}`">
            {{ t('admin.traffic.articleOpenPublic') }}
          </RouterLink>
          <FsusButton native-type="button" @click="closeDrilldown">{{ t('comment.close') }}</FsusButton>
        </FsusInlineActions>
      </template>
    </FsusDialog>
  </FsusSettingsSection>
</template>

<style scoped>
.analytics-workspace { display: grid; gap: var(--fsus-space-5); min-inline-size: 0; }
.analytics-header { display: flex; flex-wrap: wrap; align-items: flex-start; justify-content: space-between; gap: var(--fsus-space-3); }
.analytics-title-group { flex: 1 1 18rem; min-inline-size: 0; }
.analytics-title-group h2 { margin: 0; font-size: var(--fsus-typography-heading-sm-size); }
.analytics-privacy-note { margin: var(--fsus-space-1) 0 0; font-size: var(--fsus-typography-caption-sm-size); color: var(--fsus-color-text-quiet); line-height: 1.5; }
.analytics-toolbar { display: flex; flex-wrap: wrap; align-items: center; gap: var(--fsus-space-3); }
.analytics-bot-toggle { display: inline-flex; align-items: center; gap: var(--fsus-space-2); font-size: var(--fsus-typography-caption-md-size); color: var(--fsus-color-text-primary); cursor: pointer; }
.analytics-loading { display: grid; gap: var(--fsus-space-2); }
.analytics-loading p { margin: 0; font-size: var(--fsus-typography-caption-md-size); color: var(--fsus-color-text-muted); }

.analytics-kpis { display: grid; grid-template-columns: repeat(auto-fit, minmax(min(100%, 168px), 1fr)); gap: var(--fsus-space-3); }
.analytics-kpi-cell { display: grid; align-content: start; gap: var(--fsus-space-1); min-inline-size: 0; }
.analytics-kpi-meta { display: flex; flex-wrap: wrap; align-items: baseline; gap: var(--fsus-space-2); margin: 0; font-variant-numeric: tabular-nums; }
.analytics-delta { font-size: var(--fsus-typography-caption-sm-size); font-weight: 600; font-variant-numeric: tabular-nums; }
.analytics-delta--positive { color: var(--fsus-status-success); }
.analytics-delta--negative { color: var(--fsus-status-danger); }
.analytics-delta--neutral { color: var(--fsus-color-text-muted); }
.analytics-kpi-sub { font-size: var(--fsus-typography-caption-sm-size); color: var(--fsus-color-text-quiet); font-variant-numeric: tabular-nums; }

.analytics-panel { display: grid; align-content: start; gap: var(--fsus-space-3); padding: var(--fsus-space-4); border: 1px solid var(--fsus-color-border-lighter); border-radius: var(--fsus-radius-panel, 12px); background: var(--fsus-color-surface-base); min-inline-size: 0; }
.analytics-panel h3 { margin: 0; font-size: var(--fsus-typography-body-md-size); font-weight: 600; color: var(--fsus-color-text-primary); }
.analytics-panel h4 { margin: 0; font-size: var(--fsus-typography-caption-md-size); font-weight: 600; color: var(--fsus-color-text-muted); }
.analytics-panel-header { display: flex; flex-wrap: wrap; align-items: center; justify-content: space-between; gap: var(--fsus-space-2); }
.analytics-trend-title { display: flex; flex-wrap: wrap; align-items: center; gap: var(--fsus-space-3); }
.analytics-legend { display: inline-flex; flex-wrap: wrap; align-items: center; gap: var(--fsus-space-3); font-size: var(--fsus-typography-caption-sm-size); color: var(--fsus-color-text-muted); }
.legend-item { display: inline-flex; align-items: center; gap: 6px; }
.legend-swatch { display: inline-block; inline-size: 14px; block-size: 2.5px; border-radius: 2px; }
.legend-swatch--primary { background: var(--fsus-color-action-primary); }
.legend-swatch--secondary { background: var(--fsus-status-success); }
.legend-swatch--compare { border-block-start: 2px dashed var(--fsus-color-text-quiet); block-size: 0; }

.analytics-figure { display: grid; gap: var(--fsus-space-2); margin: 0; }
.analytics-readout { display: flex; flex-wrap: wrap; align-items: center; gap: var(--fsus-space-3); min-block-size: 1.5rem; font-size: var(--fsus-typography-caption-md-size); font-variant-numeric: tabular-nums; color: var(--fsus-color-text-muted); }
.analytics-readout strong { color: var(--fsus-color-text-primary); font-weight: 600; }
.analytics-readout-time { color: var(--fsus-color-action-primary); }
.analytics-readout-hint { color: var(--fsus-color-text-quiet); }

.analytics-svg { display: block; inline-size: 100%; block-size: auto; overflow: visible; border-radius: var(--fsus-radius-control, 8px); }
.analytics-svg:focus-visible { outline: 2px solid var(--fsus-color-action-primary); outline-offset: 3px; }
.chart-grid { stroke: var(--fsus-color-border-lighter); stroke-width: 1; }
.chart-axis-text { fill: var(--fsus-color-text-quiet); font-size: 11px; font-variant-numeric: tabular-nums; }
.chart-area { fill: color-mix(in srgb, var(--fsus-color-action-primary) 11%, transparent); }
.chart-line-primary { fill: none; stroke: var(--fsus-color-action-primary); stroke-width: 2.2; stroke-linejoin: round; stroke-linecap: round; }
.chart-line-secondary { fill: none; stroke: var(--fsus-status-success); stroke-width: 1.9; stroke-linejoin: round; stroke-linecap: round; }
.chart-line-compare { fill: none; stroke: var(--fsus-color-text-quiet); stroke-width: 1.6; stroke-dasharray: 4 4; stroke-linejoin: round; stroke-linecap: round; }
.chart-crosshair { stroke: var(--fsus-color-border-light); stroke-width: 1; stroke-dasharray: 2 3; }
.chart-dot-primary { fill: var(--fsus-color-action-primary); stroke: var(--fsus-color-surface-base); stroke-width: 1.5; }
.chart-dot-secondary { fill: var(--fsus-status-success); stroke: var(--fsus-color-surface-base); stroke-width: 1.5; }
.chart-dot-compare { fill: var(--fsus-color-text-quiet); stroke: var(--fsus-color-surface-base); stroke-width: 1.5; }

.analytics-details { display: grid; gap: var(--fsus-space-3); }
.analytics-details summary { cursor: pointer; font-size: var(--fsus-typography-caption-md-size); font-weight: 500; color: var(--fsus-color-text-primary); }
.analytics-page-status { font-variant-numeric: tabular-nums; font-size: var(--fsus-typography-caption-sm-size); color: var(--fsus-color-text-muted); }

.analytics-grid { display: grid; grid-template-columns: repeat(auto-fit, minmax(min(100%, 340px), 1fr)); align-items: start; gap: var(--fsus-space-4); }

.analytics-path-cell { display: grid; gap: 2px; min-inline-size: 0; }
.analytics-path-title { font-weight: 500; color: var(--fsus-color-text-primary); overflow-wrap: anywhere; }
.analytics-path-code { font-size: var(--fsus-typography-caption-sm-size); color: var(--fsus-color-text-quiet); overflow-wrap: anywhere; }

.analytics-channel-strip { display: grid; grid-template-columns: repeat(2, minmax(0, 1fr)); gap: var(--fsus-space-2); }
.analytics-channel-chip { display: grid; gap: 2px; padding: var(--fsus-space-2) var(--fsus-space-3); border: 1px solid var(--fsus-color-border-lighter); border-radius: var(--fsus-radius-control, 8px); min-inline-size: 0; }
.analytics-channel-name { font-size: var(--fsus-typography-caption-sm-size); color: var(--fsus-color-text-quiet); }
.analytics-channel-val { font-size: var(--fsus-typography-caption-md-size); font-variant-numeric: tabular-nums; color: var(--fsus-color-text-primary); }

.analytics-bar-row { display: grid; gap: var(--fsus-space-2); padding-block: var(--fsus-space-2); }
.analytics-bar-meta { display: flex; flex-wrap: wrap; justify-content: space-between; align-items: center; gap: var(--fsus-space-2); font-size: var(--fsus-typography-caption-md-size); font-variant-numeric: tabular-nums; }
.analytics-bar-label { display: inline-flex; flex-wrap: wrap; align-items: center; gap: var(--fsus-space-2); min-inline-size: 0; overflow-wrap: anywhere; }

.analytics-subgrid { display: grid; gap: var(--fsus-space-4); }
.analytics-subblock { display: grid; gap: var(--fsus-space-2); }

.drilldown-body { display: grid; gap: var(--fsus-space-4); overscroll-behavior: contain; }
.drilldown-section { display: grid; gap: var(--fsus-space-2); }
.drilldown-section h4 { margin: 0; font-size: var(--fsus-typography-caption-md-size); font-weight: 600; color: var(--fsus-color-text-primary); }
.drilldown-range { display: flex; justify-content: space-between; margin: 0; font-size: var(--fsus-typography-caption-sm-size); color: var(--fsus-color-text-quiet); font-variant-numeric: tabular-nums; }

.hour-bars { display: grid; grid-template-columns: repeat(24, minmax(0, 1fr)); align-items: end; gap: 3px; block-size: 76px; padding-block-start: var(--fsus-space-2); }
.hour-bar-col { display: grid; align-items: end; justify-items: center; block-size: 100%; position: relative; }
.hour-bar-fill { inline-size: 100%; border-radius: 2px 2px 0 0; background: var(--fsus-color-action-primary); opacity: 0.85; min-block-size: 2px; }
.hour-bar-label { position: absolute; inset-block-end: -18px; font-size: 10px; color: var(--fsus-color-text-quiet); font-variant-numeric: tabular-nums; }
.drilldown-section:last-child { padding-block-end: var(--fsus-space-4); }

.traffic-full-link { display: inline-flex; align-items: center; min-block-size: 36px; padding-inline: var(--fsus-space-3); border-radius: var(--fsus-radius-control, 8px); border: 1px solid var(--fsus-color-border-light); color: var(--fsus-color-text-primary); text-decoration: none; font-size: var(--fsus-typography-caption-md-size); font-weight: 500; }
.traffic-full-link:hover { border-color: var(--fsus-color-action-primary); color: var(--fsus-color-action-primary); }
.traffic-full-link:focus-visible { outline: 2px solid var(--fsus-color-action-primary); outline-offset: 2px; }
</style>
