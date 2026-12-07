import type {
  TrafficBrowserCode, TrafficChannelCode, TrafficDeviceCode,
} from '../../contracts/admin-site-traffic'
import { siteLocale, t, type MessageKey } from '../siteLocale'

const SUBDIVISIONS: Readonly<Record<string, MessageKey>> = {
  'CN-BJ': 'admin.traffic.region.beijing',
  'CN-SH': 'admin.traffic.region.shanghai',
  'CN-GD': 'admin.traffic.region.guangdong',
  'CN-ZJ': 'admin.traffic.region.zhejiang',
  'CN-JS': 'admin.traffic.region.jiangsu',
  'CN-SC': 'admin.traffic.region.sichuan',
  'CN-HK': 'admin.traffic.region.hongKong',
  'CN-MO': 'admin.traffic.region.macao',
}

const CHANNEL_KEYS: readonly MessageKey[] = [
  'admin.traffic.channel.direct',
  'admin.traffic.channel.search',
  'admin.traffic.channel.referral',
  'admin.traffic.channel.feed',
]

const DEVICE_KEYS: readonly MessageKey[] = [
  'admin.traffic.device.desktop',
  'admin.traffic.device.mobile',
  'admin.traffic.device.tablet',
  'admin.traffic.device.other',
]

const BROWSER_KEYS: readonly MessageKey[] = [
  'admin.traffic.browser.other',
  'admin.traffic.browser.chrome',
  'admin.traffic.browser.safari',
  'admin.traffic.browser.firefox',
  'admin.traffic.browser.edge',
  'admin.traffic.browser.bot',
  'admin.traffic.browser.feedReader',
]

export function formatRegionName(code: string, displayNames: Intl.DisplayNames): string {
  if (code.toLowerCase() === 'unknown') return t('admin.traffic.unknown')
  const upper = code.toUpperCase()
  const subdivision = SUBDIVISIONS[upper]
  if (subdivision) return t(subdivision)
  try {
    return displayNames.of(upper) ?? code
  } catch {
    return code
  }
}

export function formatChannelName(code: TrafficChannelCode): string {
  return t(CHANNEL_KEYS[code] ?? 'admin.traffic.channel.direct')
}

export function formatDeviceName(code: TrafficDeviceCode): string {
  return t(DEVICE_KEYS[code] ?? 'admin.traffic.device.other')
}

export function formatBrowserName(code: TrafficBrowserCode): string {
  return t(BROWSER_KEYS[code] ?? 'admin.traffic.browser.other')
}

export function formatCount(value: number): string {
  return new Intl.NumberFormat(siteLocale.value).format(value)
}

export function formatRatio(value: number): string {
  return new Intl.NumberFormat(siteLocale.value, { minimumFractionDigits: 1, maximumFractionDigits: 2 }).format(value)
}

export function formatShare(part: number, total: number): string {
  if (total <= 0) return '0%'
  const pct = (part / total) * 100
  if (pct > 0 && pct < 0.1) return '<0.1%'
  return `${pct.toFixed(pct >= 10 ? 0 : 1)}%`
}

export type DeltaBadge = Readonly<{
  text: string
  tone: 'positive' | 'negative' | 'neutral'
}>

export function formatPeriodDelta(current: number, previous: number): DeltaBadge | null {
  if (current === 0 && previous === 0) return null
  if (previous <= 0) {
    return { text: '+100%', tone: 'positive' }
  }
  const pct = ((current - previous) / previous) * 100
  if (Math.abs(pct) < 0.05) {
    return { text: '0%', tone: 'neutral' }
  }
  const sign = pct > 0 ? '+' : ''
  return {
    text: `${sign}${pct.toFixed(Math.abs(pct) >= 100 ? 0 : 1)}%`,
    tone: pct > 0 ? 'positive' : 'negative',
  }
}

export function formatSeriesLabel(label: string, compact = false): string {
  if (label.endsWith('Z') && label.includes('T')) {
    return compact ? label.slice(11, 16) : `${label.slice(5, 10)} ${label.slice(11, 16)} UTC`
  }
  return compact ? label.slice(5) : label
}
