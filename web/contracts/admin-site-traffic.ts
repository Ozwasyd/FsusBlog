import { encodeFrame, ProtocolError } from './aeds.ts'
import { assertAdminPermissionSession, type AdminSession } from './admin-identity.ts'
import { PodReader, PodWriter } from './binary.ts'
import { request } from './client.ts'
import { FrameType, WireRoutes } from './wire-constants.generated.ts'

export type TrafficWindow = '24h' | '7d' | '30d' | '90d'
export type TrafficChannelCode = 0 | 1 | 2 | 3
export type TrafficDeviceCode = 0 | 1 | 2 | 3
export type TrafficBrowserCode = 0 | 1 | 2 | 3 | 4 | 5 | 6

export type TrafficSeriesPoint = Readonly<{
  label: string
  views: number
  uniqueVisitors: number
  prevViews: number
  verifiedReads: number
}>

export type TrafficRegionRow = Readonly<{
  region: string
  views: number
}>

export type TrafficPathRow = Readonly<{
  path: string
  articleId: number
  title: string
  views: number
  verifiedReads: number
}>

export type TrafficChannelRow = Readonly<{
  channel: TrafficChannelCode
  views: number
}>

export type TrafficReferrerRow = Readonly<{
  channel: TrafficChannelCode
  domain: string
  views: number
}>

export type TrafficDeviceRow = Readonly<{
  device: TrafficDeviceCode
  views: number
}>

export type TrafficBrowserRow = Readonly<{
  browser: TrafficBrowserCode
  isBot: boolean
  views: number
}>

export type TrafficDwellBuckets = Readonly<{
  under20s: number
  from20To60s: number
  from60To180s: number
  over180s: number
}>

export type AdminSiteTraffic = Readonly<{
  enabled: boolean
  regionsConfigured: boolean
  window: TrafficWindow
  includeBots: boolean
  retentionDays: number
  hourlyRetentionDays: number
  totalViews: number
  prevTotalViews: number
  totalUniqueVisitors: number
  prevUniqueVisitors: number
  avgDailyUniqueVisitors: number
  verifiedReads: number
  prevVerifiedReads: number
  botViews: number
  prevBotViews: number
  feedViews: number
  prevFeedViews: number
  series: readonly TrafficSeriesPoint[]
  // Convenience alias matching legacy daily consumers
  days: readonly { date: string; views: number; uniqueVisitors: number; prevViews: number; verifiedReads: number }[]
  regions: readonly TrafficRegionRow[]
  topPaths: readonly TrafficPathRow[]
  channels: readonly TrafficChannelRow[]
  referrers: readonly TrafficReferrerRow[]
  devices: readonly TrafficDeviceRow[]
  browsers: readonly TrafficBrowserRow[]
  dwell: TrafficDwellBuckets
}>

export type AdminSiteTrafficArticleDetail = Readonly<{
  articleId: number
  title: string
  window: TrafficWindow
  totalAllTimeReads: number
  windowViews: number
  windowVerifiedReads: number
  dwell: TrafficDwellBuckets
  points: readonly { label: string; reads: number }[]
  hourOfDay: readonly number[]
  regionsConfigured: boolean
  regions: readonly TrafficRegionRow[]
}>

const WINDOW_BY_KIND: readonly TrafficWindow[] = ['24h', '7d', '30d', '90d']

function requireCount(value: number, max: number, label: string): number {
  if (!Number.isSafeInteger(value) || value < 0 || value > max) {
    throw new ProtocolError(`Invalid site traffic ${label}.`)
  }
  return value
}

function requireNonNegI64(reader: PodReader, label: string): number {
  const value = Number(reader.i64())
  if (!Number.isSafeInteger(value) || value < 0) {
    throw new ProtocolError(`Invalid site traffic ${label}.`)
  }
  return value
}

function validSeriesLabel(label: string, window: TrafficWindow): boolean {
  if (window === '24h') {
    return /^\d{4}-\d{2}-\d{2}T\d{2}:00Z$/.test(label)
  }
  if (!/^\d{4}-\d{2}-\d{2}$/.test(label) || label.startsWith('0000-')) return false
  const ts = Date.parse(label + 'T00:00:00Z')
  return Number.isFinite(ts) && new Date(ts).toISOString().slice(0, 10) === label
}

export function readAdminSiteTraffic(
  session: AdminSession,
  options?: { window?: TrafficWindow; includeBots?: boolean },
  signal?: AbortSignal,
): Promise<AdminSiteTraffic> {
  const windowKind = options?.window ?? '30d'
  const bots = options?.includeBots ? '1' : '0'
  const url = `${WireRoutes.AdminSiteTraffic}?window=${encodeURIComponent(windowKind)}&bots=${bots}`
  return request(url, FrameType.AdminSiteTraffic, (payload, headers) => {
    assertAdminPermissionSession(session, headers)
    return decodeAdminSiteTraffic(payload)
  }, signal)
}

export function readAdminSiteTrafficArticleDetail(
  session: AdminSession,
  articleId: number,
  options?: { window?: TrafficWindow; includeBots?: boolean },
  signal?: AbortSignal,
): Promise<AdminSiteTrafficArticleDetail> {
  if (!Number.isSafeInteger(articleId) || articleId <= 0) {
    return Promise.reject(new ProtocolError('Invalid article id.'))
  }
  const windowKind = options?.window ?? '30d'
  const bots = options?.includeBots ? '1' : '0'
  const path = WireRoutes.AdminSiteTrafficArticleDetail.replace('{id:int}', String(articleId))
  const url = `${path}?window=${encodeURIComponent(windowKind)}&bots=${bots}`
  return request(url, FrameType.AdminSiteTrafficArticleDetail, (payload, headers) => {
    assertAdminPermissionSession(session, headers)
    return decodeAdminSiteTrafficArticleDetail(payload)
  }, signal)
}

export function sendPublicTrafficPageview(path: string): void {
  if (typeof fetch !== 'function' || !path || path.length > 128) return
  try {
    const writer = new PodWriter()
    writer.text(path, 128)
    const frame = encodeFrame(FrameType.PublicTrafficPageview, writer.finish())
    void fetch(WireRoutes.PublicTrafficPageview, {
      method: 'POST',
      headers: { 'Content-Type': 'application/octet-stream' },
      body: frame,
      keepalive: true,
      credentials: 'same-origin',
    }).catch(() => {})
  } catch {
    // Never interrupt public reading navigation on telemetry errors.
  }
}

export function decodeAdminSiteTraffic(payload: Uint8Array): AdminSiteTraffic {
  const reader = new PodReader(payload)
  const enabled = reader.bool()
  const regionsConfigured = reader.bool()
  const windowIdx = reader.i32()
  if (windowIdx < 0 || windowIdx >= WINDOW_BY_KIND.length) {
    throw new ProtocolError('Invalid site traffic window.')
  }
  const window = WINDOW_BY_KIND[windowIdx]!
  const includeBots = reader.bool()
  const retentionDays = requireCount(reader.i32(), 3650, 'retentionDays')
  const hourlyRetentionDays = requireCount(reader.i32(), 90, 'hourlyRetentionDays')
  if (!enabled && regionsConfigured) {
    throw new ProtocolError('Invalid site traffic snapshot.')
  }

  const totalViews = requireNonNegI64(reader, 'totalViews')
  const prevTotalViews = requireNonNegI64(reader, 'prevTotalViews')
  const totalUniqueVisitors = requireNonNegI64(reader, 'totalUniqueVisitors')
  const prevUniqueVisitors = requireNonNegI64(reader, 'prevUniqueVisitors')
  const avgDailyUniqueVisitors = requireNonNegI64(reader, 'avgDailyUniqueVisitors')
  const verifiedReads = requireNonNegI64(reader, 'verifiedReads')
  const prevVerifiedReads = requireNonNegI64(reader, 'prevVerifiedReads')
  const botViews = requireNonNegI64(reader, 'botViews')
  const prevBotViews = requireNonNegI64(reader, 'prevBotViews')
  const feedViews = requireNonNegI64(reader, 'feedViews')
  const prevFeedViews = requireNonNegI64(reader, 'prevFeedViews')

  const seriesCount = requireCount(reader.i32(), 90, 'series')
  if (!enabled && seriesCount !== 0) throw new ProtocolError('Invalid site traffic snapshot.')
  const series: TrafficSeriesPoint[] = []
  let prevLabel = ''
  for (let i = 0; i < seriesCount; i++) {
    const label = reader.text(20)
    const views = requireNonNegI64(reader, 'series views')
    const uniqueVisitors = requireNonNegI64(reader, 'series uv')
    const prevViews = requireNonNegI64(reader, 'series prevViews')
    const pointReads = requireNonNegI64(reader, 'series verifiedReads')
    if (!validSeriesLabel(label, window) || label <= prevLabel) {
      throw new ProtocolError('Invalid site traffic series label.')
    }
    series.push({ label, views, uniqueVisitors, prevViews, verifiedReads: pointReads })
    prevLabel = label
  }

  const regionCount = requireCount(reader.i32(), 30, 'regions')
  if (!regionsConfigured && regionCount !== 0) throw new ProtocolError('Invalid site traffic regions.')
  const regions: TrafficRegionRow[] = []
  const seenRegions = new Set<string>()
  for (let i = 0; i < regionCount; i++) {
    const region = reader.text(7)
    const views = requireNonNegI64(reader, 'region views')
    if (!/^(?:[A-Z]{2}(?:-[A-Z0-9]{1,3})?|unknown)$/.test(region) || views <= 0 || seenRegions.has(region)) {
      throw new ProtocolError('Invalid site traffic region.')
    }
    regions.push({ region, views })
    seenRegions.add(region)
  }

  const pathCount = requireCount(reader.i32(), 30, 'paths')
  const topPaths: TrafficPathRow[] = []
  for (let i = 0; i < pathCount; i++) {
    const path = reader.text(128)
    const articleId = reader.i32()
    const title = reader.text(256)
    const views = requireNonNegI64(reader, 'path views')
    const reads = requireNonNegI64(reader, 'path reads')
    if (!path.startsWith('/') || articleId < 0) {
      throw new ProtocolError('Invalid site traffic path.')
    }
    topPaths.push({ path, articleId, title, views, verifiedReads: reads })
  }

  const channelCount = requireCount(reader.i32(), 4, 'channels')
  const channels: TrafficChannelRow[] = []
  for (let i = 0; i < channelCount; i++) {
    const channel = reader.i32()
    const views = requireNonNegI64(reader, 'channel views')
    if (channel < 0 || channel > 3) throw new ProtocolError('Invalid site traffic channel.')
    channels.push({ channel: channel as TrafficChannelCode, views })
  }

  const referrerCount = requireCount(reader.i32(), 30, 'referrers')
  const referrers: TrafficReferrerRow[] = []
  for (let i = 0; i < referrerCount; i++) {
    const channel = reader.i32()
    const domain = reader.text(128)
    const views = requireNonNegI64(reader, 'referrer views')
    if (channel < 0 || channel > 3 || !domain) throw new ProtocolError('Invalid site traffic referrer.')
    referrers.push({ channel: channel as TrafficChannelCode, domain, views })
  }

  const deviceCount = requireCount(reader.i32(), 4, 'devices')
  const devices: TrafficDeviceRow[] = []
  for (let i = 0; i < deviceCount; i++) {
    const device = reader.i32()
    const views = requireNonNegI64(reader, 'device views')
    if (device < 0 || device > 3) throw new ProtocolError('Invalid site traffic device.')
    devices.push({ device: device as TrafficDeviceCode, views })
  }

  const browserCount = requireCount(reader.i32(), 14, 'browsers')
  const browsers: TrafficBrowserRow[] = []
  for (let i = 0; i < browserCount; i++) {
    const browser = reader.i32()
    const isBot = reader.bool()
    const views = requireNonNegI64(reader, 'browser views')
    if (browser < 0 || browser > 6) throw new ProtocolError('Invalid site traffic browser.')
    browsers.push({ browser: browser as TrafficBrowserCode, isBot, views })
  }

  const dwell: TrafficDwellBuckets = {
    under20s: requireNonNegI64(reader, 'dwell0'),
    from20To60s: requireNonNegI64(reader, 'dwell1'),
    from60To180s: requireNonNegI64(reader, 'dwell2'),
    over180s: requireNonNegI64(reader, 'dwell3'),
  }
  reader.finish()

  const days = series.map(point => ({
    date: point.label,
    views: point.views,
    uniqueVisitors: point.uniqueVisitors,
    prevViews: point.prevViews,
    verifiedReads: point.verifiedReads,
  }))

  return {
    enabled,
    regionsConfigured,
    window,
    includeBots,
    retentionDays,
    hourlyRetentionDays,
    totalViews,
    prevTotalViews,
    totalUniqueVisitors,
    prevUniqueVisitors,
    avgDailyUniqueVisitors,
    verifiedReads,
    prevVerifiedReads,
    botViews,
    prevBotViews,
    feedViews,
    prevFeedViews,
    series,
    days,
    regions,
    topPaths,
    channels,
    referrers,
    devices,
    browsers,
    dwell,
  }
}

export function decodeAdminSiteTrafficArticleDetail(payload: Uint8Array): AdminSiteTrafficArticleDetail {
  const reader = new PodReader(payload)
  const articleId = reader.i32()
  if (articleId <= 0) throw new ProtocolError('Invalid article traffic detail id.')
  const title = reader.text(256)
  const windowIdx = reader.i32()
  if (windowIdx < 0 || windowIdx >= WINDOW_BY_KIND.length) {
    throw new ProtocolError('Invalid article traffic detail window.')
  }
  const window = WINDOW_BY_KIND[windowIdx]!
  const totalAllTimeReads = requireNonNegI64(reader, 'allTimeReads')
  const windowViews = requireNonNegI64(reader, 'windowViews')
  const windowVerifiedReads = requireNonNegI64(reader, 'windowVerifiedReads')
  const dwell: TrafficDwellBuckets = {
    under20s: requireNonNegI64(reader, 'article dwell0'),
    from20To60s: requireNonNegI64(reader, 'article dwell1'),
    from60To180s: requireNonNegI64(reader, 'article dwell2'),
    over180s: requireNonNegI64(reader, 'article dwell3'),
  }
  const pointCount = requireCount(reader.i32(), 90, 'article series')
  const points: { label: string; reads: number }[] = []
  let prevLabel = ''
  for (let i = 0; i < pointCount; i++) {
    const label = reader.text(20)
    const reads = requireNonNegI64(reader, 'article point reads')
    if (!validSeriesLabel(label, window) || label <= prevLabel) {
      throw new ProtocolError('Invalid article traffic detail label.')
    }
    points.push({ label, reads })
    prevLabel = label
  }
  const hourOfDay: number[] = []
  for (let h = 0; h < 24; h++) {
    hourOfDay.push(requireNonNegI64(reader, 'article hourOfDay'))
  }
  const regionsConfigured = reader.bool()
  const regionCount = requireCount(reader.i32(), 64, 'article regions')
  if (!regionsConfigured && regionCount !== 0) {
    throw new ProtocolError('Invalid article traffic regions.')
  }
  const regions: TrafficRegionRow[] = []
  const seenRegions = new Set<string>()
  for (let i = 0; i < regionCount; i++) {
    const region = reader.text(7)
    const views = requireNonNegI64(reader, 'article region views')
    if (!/^(?:[A-Z]{2}(?:-[A-Z0-9]{1,3})?|unknown)$/.test(region) || views <= 0 || seenRegions.has(region)) {
      throw new ProtocolError('Invalid article traffic region.')
    }
    regions.push({ region, views })
    seenRegions.add(region)
  }
  reader.finish()
  return {
    articleId,
    title,
    window,
    totalAllTimeReads,
    windowViews,
    windowVerifiedReads,
    dwell,
    points,
    hourOfDay,
    regionsConfigured,
    regions,
  }
}

function csvCell(value: string | number): string {
  let text = String(value)
  if (/^[=+\-@\t\r]/.test(text)) {
    text = `'${text}`
  }
  if (/[",\r\n]/.test(text)) {
    return `"${text.replace(/"/g, '""')}"`
  }
  return text
}

const CHANNEL_CSV_NAMES = ['direct', 'search', 'referral', 'feed'] as const
const DEVICE_CSV_NAMES = ['desktop', 'mobile', 'tablet', 'other'] as const
const BROWSER_CSV_NAMES = ['other', 'chrome', 'safari', 'firefox', 'edge', 'bot', 'feed_reader'] as const

export function buildSiteTrafficCsv(snapshot: AdminSiteTraffic): string {
  const rows: string[] = []
  const push = (...cols: (string | number)[]) => rows.push(cols.map(csvCell).join(','))

  push('section', 'key', 'label', 'value', 'secondary', 'tertiary')
  push('summary', 'window', snapshot.window, snapshot.includeBots ? 'include_bots' : 'human_only', snapshot.retentionDays, snapshot.hourlyRetentionDays)
  push('summary', 'total_views', 'Total Views', snapshot.totalViews, snapshot.prevTotalViews, '')
  push('summary', 'unique_visitors', 'Unique Visitors', snapshot.totalUniqueVisitors, snapshot.prevUniqueVisitors, snapshot.avgDailyUniqueVisitors)
  push('summary', 'verified_reads', 'Verified Reads (>=8s)', snapshot.verifiedReads, snapshot.prevVerifiedReads, '')
  push('summary', 'bot_views', 'Bot Views', snapshot.botViews, snapshot.prevBotViews, '')
  push('summary', 'feed_views', 'Feed Views', snapshot.feedViews, snapshot.prevFeedViews, '')

  for (const pt of snapshot.series) {
    push('series', pt.label, pt.label, pt.views, pt.uniqueVisitors, pt.verifiedReads)
  }
  for (const r of snapshot.regions) {
    push('region', r.region, r.region, r.views, '', '')
  }
  for (const p of snapshot.topPaths) {
    push('path', p.path, p.title || p.path, p.views, p.verifiedReads, p.articleId)
  }
  for (const ch of snapshot.channels) {
    push('channel', CHANNEL_CSV_NAMES[ch.channel] ?? 'direct', CHANNEL_CSV_NAMES[ch.channel] ?? 'direct', ch.views, '', '')
  }
  for (const rf of snapshot.referrers) {
    push('referrer', rf.domain, CHANNEL_CSV_NAMES[rf.channel] ?? 'direct', rf.views, '', '')
  }
  for (const dev of snapshot.devices) {
    push('device', DEVICE_CSV_NAMES[dev.device] ?? 'other', DEVICE_CSV_NAMES[dev.device] ?? 'other', dev.views, '', '')
  }
  for (const br of snapshot.browsers) {
    push('browser', BROWSER_CSV_NAMES[br.browser] ?? 'other', br.isBot ? 'bot' : 'human', br.views, '', '')
  }
  push('dwell', 'under_20s', '<20s', snapshot.dwell.under20s, '', '')
  push('dwell', '20_to_60s', '20-60s', snapshot.dwell.from20To60s, '', '')
  push('dwell', '60_to_180s', '60-180s', snapshot.dwell.from60To180s, '', '')
  push('dwell', 'over_180s', '>=180s', snapshot.dwell.over180s, '', '')

  return '\uFEFF' + rows.join('\r\n') + '\r\n'
}
