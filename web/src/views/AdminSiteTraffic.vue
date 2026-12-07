<script setup lang="ts">
import { computed, onMounted, ref, shallowRef } from 'vue'
import { RouterLink } from 'vue-router'
import {
  FsusAlert, FsusButton, FsusDistributionList, FsusEmptyState, FsusInlineActions,
  FsusKpiGroup, FsusProgress, FsusSettingsSection, FsusSkeleton, FsusStatistic,
} from '@ozwasyd/fsusui'
import { ApiError } from '../../contracts/aeds'
import type { AdminSession } from '../../contracts/admin-identity'
import { readAdminSiteTraffic } from '../../contracts/admin-site-traffic'
import { siteLocale, t, type MessageKey } from '../siteLocale'
import { useDelayedBusy } from '../delayedBusy'
import { isAdminSessionLost, useAdminRequests } from './adminSessionClear'
import { formatCount, formatPeriodDelta, formatRegionName, formatShare } from './trafficFormatting'

const props = defineProps<{ session: AdminSession; sessionSignal: AbortSignal }>()
const emit = defineEmits<{ 'session-lost': [error: ApiError] }>()
const observation = shallowRef<Awaited<ReturnType<typeof readAdminSiteTraffic>>>()
const busy = ref(false)
const refreshLoading = useDelayedBusy(() => busy.value)
const error = ref<MessageKey | ''>('')

const total = computed(() => observation.value?.totalViews ?? 0)
const pvDelta = computed(() => observation.value ? formatPeriodDelta(observation.value.totalViews, observation.value.prevTotalViews) : null)
const peak = computed(() => Math.max(1, ...observation.value?.days.map(day => day.views) ?? []))
const points = computed(() => observation.value?.days.map((day, index, days) =>
  `${days.length === 1 ? 150 : index * 300 / (days.length - 1)},${90 - day.views / peak.value * 80}`).join(' ') ?? '')
const topRegions = computed(() => [...observation.value?.regions ?? []].sort((a, b) => b.views - a.views).slice(0, 6))
const regionTotal = computed(() => observation.value?.regions.reduce((sum, r) => sum + r.views, 0) ?? 0)
const regionPeak = computed(() => Math.max(1, ...topRegions.value.map(region => region.views)))
const regionNames = computed(() => new Intl.DisplayNames([siteLocale.value], { type: 'region' }))

const requests = useAdminRequests(() => [props.session, props.sessionSignal] as const, () => {
  observation.value = undefined
  busy.value = false
  error.value = ''
})

async function load() {
  if (busy.value || props.sessionSignal.aborted) return
  const req = requests.start()
  busy.value = true
  error.value = ''
  try {
    const result = await readAdminSiteTraffic(props.session, { window: '30d', includeBots: false }, req.signal)
    if (!req.signal.aborted) {
      observation.value = result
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
onMounted(() => { void load() })
</script>

<template>
  <FsusSettingsSection class="admin-traffic" v-bind="{ 'aria-busy': busy, 'aria-labelledby': 'admin-traffic-heading' }">
    <header class="traffic-heading">
      <div>
        <h2 id="admin-traffic-heading">{{ t('admin.traffic.title') }}</h2>
        <p>{{ t('admin.traffic.period') }}</p>
      </div>
      <FsusInlineActions>
        <RouterLink class="traffic-full-link" to="/admin/analytics">{{ t('admin.traffic.openFull') }}</RouterLink>
        <FsusButton :loading="refreshLoading" @click="load">{{ t('admin.traffic.refresh') }}</FsusButton>
      </FsusInlineActions>
    </header>

    <div v-if="busy && !observation" class="traffic-loading" role="status">
      <p>{{ t('admin.traffic.loading') }}</p>
      <FsusSkeleton :rows="4" />
    </div>
    <FsusAlert v-else-if="error" :title="t(error)" tone="danger" :closable="false" />
    <FsusEmptyState v-else-if="observation && !observation.enabled" :title="t('admin.traffic.disabled')" :description="t('admin.traffic.disabledHint')" role="status" />
    <template v-else-if="observation">
      <FsusKpiGroup>
        <div class="traffic-kpi-cell">
          <FsusStatistic class="traffic-total" :title="t('admin.traffic.total')" :value="formatCount(observation.totalViews)" />
          <span v-if="pvDelta" class="traffic-delta" :class="`traffic-delta--${pvDelta.tone}`">{{ pvDelta.text }}</span>
        </div>
        <FsusStatistic :title="t('admin.traffic.avgDailyUv')" :value="formatCount(observation.avgDailyUniqueVisitors)" />
        <FsusStatistic :title="t('admin.traffic.verifiedReads')" :value="formatCount(observation.verifiedReads)" />
      </FsusKpiGroup>
      <div class="traffic-grid">
        <section class="traffic-card" aria-labelledby="traffic-trend-heading">
          <h3 id="traffic-trend-heading">{{ t('admin.traffic.trend') }}</h3>
          <FsusEmptyState v-if="total === 0" :title="t('admin.traffic.empty')" role="status" />
          <template v-else>
            <svg class="traffic-chart" viewBox="0 0 300 100" role="img" :aria-label="t('admin.traffic.chart')">
              <line x1="0" y1="90" x2="300" y2="90" class="traffic-axis" />
              <polyline :points="points" class="traffic-line" />
            </svg>
            <p class="traffic-range"><span>{{ observation.days[0]?.date }}</span><span>{{ observation.days.at(-1)?.date }}</span></p>
          </template>
        </section>
        <section class="traffic-card" aria-labelledby="traffic-regions-heading">
          <h3 id="traffic-regions-heading">{{ t('admin.traffic.regions') }}</h3>
          <FsusEmptyState v-if="!observation.regionsConfigured" :title="t('admin.traffic.regionsUnconfigured')" role="status" />
          <FsusEmptyState v-else-if="!topRegions.length" :title="t('admin.traffic.regionsEmpty')" role="status" />
          <FsusDistributionList v-else>
            <div v-for="row in topRegions" :key="row.region" class="traffic-region">
              <div class="traffic-region-meta">
                <span>{{ formatRegionName(row.region, regionNames) }}</span>
                <span>{{ formatCount(row.views) }} · {{ formatShare(row.views, regionTotal) }}</span>
              </div>
              <FsusProgress :percentage="row.views / regionPeak * 100" :show-text="false" :aria-label="formatRegionName(row.region, regionNames)" />
            </div>
          </FsusDistributionList>
        </section>
      </div>
    </template>
  </FsusSettingsSection>
</template>

<style scoped>
.traffic-heading { display: flex; flex-wrap: wrap; align-items: flex-start; justify-content: space-between; gap: var(--fsus-space-3); margin-block-end: var(--fsus-space-4); }
.traffic-heading > div { flex: 1 1 16rem; min-inline-size: 0; }
.traffic-heading h2 { margin: 0; font-size: var(--fsus-typography-heading-sm-size); }
.traffic-heading p { margin: var(--fsus-space-1) 0 0; font-size: var(--fsus-typography-caption-md-size); color: var(--fsus-color-text-quiet); }
.traffic-full-link { display: inline-flex; align-items: center; min-block-size: 36px; padding-inline: var(--fsus-space-3); border-radius: var(--fsus-radius-control, 8px); border: 1px solid var(--fsus-color-border-light); color: var(--fsus-color-text-primary); text-decoration: none; font-size: var(--fsus-typography-caption-md-size); font-weight: 500; }
.traffic-full-link:hover { border-color: var(--fsus-color-action-primary); color: var(--fsus-color-action-primary); }
.traffic-full-link:focus-visible { outline: 2px solid var(--fsus-color-action-primary); outline-offset: 2px; }
.traffic-kpi-cell { display: grid; align-content: start; gap: var(--fsus-space-1); }
.traffic-delta { font-size: var(--fsus-typography-caption-sm-size); font-weight: 600; font-variant-numeric: tabular-nums; }
.traffic-delta--positive { color: var(--fsus-status-success); }
.traffic-delta--negative { color: var(--fsus-status-danger); }
.traffic-delta--neutral { color: var(--fsus-color-text-muted); }
.traffic-grid { display: grid; grid-template-columns: repeat(auto-fit, minmax(min(100%, 280px), 1fr)); align-items: start; gap: var(--fsus-space-4); margin-block-start: var(--fsus-space-4); }
.traffic-card { display: grid; align-content: start; gap: var(--fsus-space-3); padding: var(--fsus-space-4); border: 1px solid var(--fsus-color-border-lighter); border-radius: var(--fsus-radius-panel, 12px); background: var(--fsus-color-surface-base); min-inline-size: 0; }
.traffic-card h3 { margin: 0; font-size: var(--fsus-typography-body-md-size); font-weight: 600; color: var(--fsus-color-text-primary); }
.traffic-chart { display: block; inline-size: 100%; block-size: auto; overflow: visible; }
.traffic-axis { stroke: var(--fsus-color-border-subtle); stroke-width: 1; }
.traffic-line { fill: none; stroke: var(--fsus-color-action-primary); stroke-width: 2; stroke-linejoin: round; stroke-linecap: round; }
.traffic-range { display: flex; justify-content: space-between; margin: 0; font-size: var(--fsus-typography-caption-sm-size); font-variant-numeric: tabular-nums; color: var(--fsus-color-text-muted); }
.traffic-region { display: grid; gap: var(--fsus-space-2); padding-block: var(--fsus-space-2); }
.traffic-region-meta { display: flex; justify-content: space-between; gap: var(--fsus-space-3); font-variant-numeric: tabular-nums; }
.traffic-loading { display: grid; gap: var(--fsus-space-2); }
.traffic-loading p { margin: 0; font-size: var(--fsus-typography-caption-md-size); color: var(--fsus-color-text-muted); }
</style>
