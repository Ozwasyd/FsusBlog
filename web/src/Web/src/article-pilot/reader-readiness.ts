type ReaderReadiness = {
  root: HTMLElement
  body: HTMLElement
  initial: Promise<unknown>
  commentsSettled: () => boolean
  navigationOpen: () => boolean
  prewarmEnabled: boolean
  warm: () => void
  signal: AbortSignal
}

const minimumWarmDownlinkMbps = 1

export function observeReaderReadiness({ root, body, initial, commentsSettled, navigationOpen, prewarmEnabled, warm, signal }: ReaderReadiness) {
  const connection = (navigator as Navigator & {
    connection?: { saveData?: boolean; downlink?: number; effectiveType?: string }
  }).connection
  const reduceData = matchMedia('(prefers-reduced-data: reduce)')
  const decoding = new WeakMap<HTMLImageElement, { src: string; ready: boolean }>()
  let contentSettled = false
  let readable = false
  let frame = 0
  let idle = 0
  let idleAttempted = false

  function readerVisible() {
    return !signal.aborted && document.visibilityState === 'visible' &&
      root.isConnected && !root.closest('[inert]') && commentsSettled() && !navigationOpen() &&
      !Array.from(document.querySelectorAll('dialog[open], [aria-modal="true"]')).some(element => element.getClientRects().length > 0)
  }

  function permitsSpeculation() {
    const downlink = connection?.downlink
    const type = connection?.effectiveType
    return prewarmEnabled && !connection?.saveData && !reduceData.matches && type !== 'slow-2g' && type !== '2g' &&
      (downlink === undefined || downlink > minimumWarmDownlinkMbps)
  }

  function visibleImagesReady() {
    for (const image of root.querySelectorAll('img')) {
      const { left, right, top, bottom } = image.getBoundingClientRect()
      if (right <= 0 || left >= innerWidth || bottom <= 0 || top >= innerHeight || right <= left || bottom <= top) continue
      if (!image.complete) return false
      // An errored image has already fallen back to its existing alt treatment.
      if (!image.naturalWidth) continue
      const old = decoding.get(image)
      if (old?.src === image.currentSrc) {
        if (old.ready) continue
        return false
      }
      const observed = { src: image.currentSrc, ready: false }
      decoding.set(image, observed)
      void image.decode().catch(() => undefined).then(() => {
        observed.ready = true
        schedule()
      })
      return false
    }
    return true
  }

  function inspect() {
    frame = 0
    if (!readerVisible() || !body.getClientRects().length || body.checkVisibility?.({ visibilityProperty: true, opacityProperty: true }) === false ||
        document.fonts.status === 'loading' || !visibleImagesReady()) return
    if (!readable) {
      readable = true
      performance.mark('fsus-article-reading-ready')
    }
    if (!idleAttempted && !idle && permitsSpeculation() && typeof requestIdleCallback === 'function') {
      idle = requestIdleCallback(deadline => {
        idle = 0
        if (!readerVisible() || !permitsSpeculation() || document.fonts.status === 'loading' || !visibleImagesReady()) return
        if (deadline.timeRemaining() < 8) { schedule(); return }
        idleAttempted = true
        warm()
      })
    }
  }

  function schedule() {
    if (frame || idleAttempted || !contentSettled || !readerVisible()) return
    // Allow a paint with the settled reader state before offering the idle work.
    frame = requestAnimationFrame(() => { frame = requestAnimationFrame(inspect) })
  }

  const observer = new MutationObserver(schedule)
  observer.observe(root, { subtree: true, childList: true, attributes: true, attributeFilter: ['hidden', 'inert', 'open', 'aria-modal'] })
  root.addEventListener('load', schedule, { capture: true, signal })
  root.addEventListener('error', schedule, { capture: true, signal })
  document.fonts.addEventListener('loadingdone', schedule, { signal })
  document.fonts.addEventListener('loadingerror', schedule, { signal })
  document.addEventListener('visibilitychange', schedule, { signal })
  window.addEventListener('scroll', schedule, { passive: true, signal })
  window.addEventListener('resize', schedule, { passive: true, signal })
  signal.addEventListener('abort', () => {
    observer.disconnect()
    if (frame) cancelAnimationFrame(frame)
    if (idle) cancelIdleCallback(idle)
  }, { once: true })
  void initial.then(() => {
    contentSettled = true
    schedule()
  })

  return () => readable && readerVisible() && permitsSpeculation() && document.fonts.status !== 'loading' && visibleImagesReady()
}
