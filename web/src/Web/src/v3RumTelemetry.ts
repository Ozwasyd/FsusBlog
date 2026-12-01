import type { Router } from 'vue-router'
import { encodeV3JsonFrame } from '../../Contracts/v3-transport'

interface FetchLaterResult {
  readonly activated: boolean
}

type FetchLaterFn = (
  input: string | URL | Request,
  init?: RequestInit & { activateAfter?: number },
) => FetchLaterResult

function ensureFetchLater(): FetchLaterFn {
  const g = globalThis as typeof globalThis & { fetchLater?: FetchLaterFn }
  if (typeof g.fetchLater === 'function') return g.fetchLater.bind(g)

  // Minimal polyfill per modern-web-guidance `full-session-analytics`
  const polyfill: FetchLaterFn = (url, init = {}) => {
    let timeoutHandle: ReturnType<typeof setTimeout> | undefined
    let activated = false

    const sendNow = () => {
      if (!init.signal?.aborted) {
        activated = true
        void fetch(url, { ...init, keepalive: true }).catch(() => {})
      }
      destroy()
    }

    const onVisibility = () => {
      if (document.visibilityState === 'hidden') sendNow()
    }

    const destroy = () => {
      document.removeEventListener('visibilitychange', onVisibility)
      if (timeoutHandle !== undefined) clearTimeout(timeoutHandle)
    }

    if (document.visibilityState === 'hidden') {
      queueMicrotask(sendNow)
    } else {
      document.addEventListener('visibilitychange', onVisibility)
      if (typeof init.activateAfter === 'number' && init.activateAfter >= 0) {
        timeoutHandle = setTimeout(sendNow, init.activateAfter)
      }
    }

    init.signal?.addEventListener('abort', destroy, { once: true })
    return {
      get activated() {
        return activated
      },
    }
  }
  g.fetchLater = polyfill
  return polyfill
}

function detectUaFamily(): string {
  const ua = navigator.userAgent
  if (/Edg\//.test(ua)) return 'edge'
  if (/Chrome\//.test(ua)) return 'chrome'
  if (/Firefox\//.test(ua)) return 'firefox'
  if (/Safari\//.test(ua)) return 'safari'
  return 'browser'
}

export function installV3RumTelemetry(router: Router): void {
  if (typeof window === 'undefined' || typeof PerformanceObserver === 'undefined') return
  const fetchLater = ensureFetchLater()

  const metrics: { route: string; ttfbMs?: number; lcpMs?: number; inpMs?: number; cls: number } = {
    route: location.pathname || '/',
    cls: 0,
  }
  let controller: AbortController | null = null

  const nav = performance.getEntriesByType('navigation')[0] as PerformanceNavigationTiming | undefined
  if (nav && Number.isFinite(nav.responseStart) && nav.responseStart >= 0) {
    metrics.ttfbMs = Math.round(nav.responseStart * 10) / 10
  }

  const queueBeacon = () => {
    // Only record public reading routes to avoid cluttering admin diagnostics
    if (metrics.route.startsWith('/admin')) return
    controller?.abort()
    controller = new AbortController()
    const payload = {
      route: metrics.route,
      ...(metrics.ttfbMs !== undefined ? { ttfbMs: metrics.ttfbMs } : {}),
      ...(metrics.lcpMs !== undefined ? { lcpMs: metrics.lcpMs } : {}),
      ...(metrics.inpMs !== undefined ? { inpMs: metrics.inpMs } : {}),
      cls: Math.round(metrics.cls * 1000) / 1000,
      uaFamily: detectUaFamily(),
      region: (navigator.language || 'unknown').slice(0, 16),
    }
    try {
      fetchLater('/api/binary/telemetry/rum', {
        method: 'POST',
        credentials: 'omit',
        headers: {
          Accept: 'application/octet-stream',
          'Content-Type': 'application/octet-stream',
        },
        body: encodeV3JsonFrame(payload),
        signal: controller.signal,
      })
    } catch {
      // Ignore fetchLater quota errors gracefully.
    }
  }

  try {
    const lcpObs = new PerformanceObserver(list => {
      const last = list.getEntries().at(-1)
      if (last) {
        metrics.lcpMs = Math.round(last.startTime * 10) / 10
        queueBeacon()
      }
    })
    lcpObs.observe({ type: 'largest-contentful-paint', buffered: true })
  } catch {}

  try {
    const clsObs = new PerformanceObserver(list => {
      for (const entry of list.getEntries() as Array<PerformanceEntry & { value?: number; hadRecentInput?: boolean }>) {
        if (!entry.hadRecentInput && typeof entry.value === 'number') {
          metrics.cls += entry.value
        }
      }
      queueBeacon()
    })
    clsObs.observe({ type: 'layout-shift', buffered: true })
  } catch {}

  try {
    const inpObs = new PerformanceObserver(list => {
      for (const entry of list.getEntries() as Array<PerformanceEntry & { duration: number }>) {
        if (metrics.inpMs === undefined || entry.duration > metrics.inpMs) {
          metrics.inpMs = Math.round(entry.duration * 10) / 10
        }
      }
      queueBeacon()
    })
    inpObs.observe({ type: 'event', buffered: true } as PerformanceObserverInit)
  } catch {}

  router.afterEach(to => {
    metrics.route = to.path || '/'
    queueBeacon()
  })

  queueBeacon()
}
