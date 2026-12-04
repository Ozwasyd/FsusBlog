import { requestArticleReadChallenge, submitArticleReadProof } from '../../Contracts/article-read'

export type ArticleCoordinate = { id: number; publication: bigint }

const submissionClockMarginMs = 250

export function observeVisibleArticleRead(
  element: HTMLElement,
  { id, publication }: ArticleCoordinate,
  current: () => boolean = () => true,
  claimChallenge: () => boolean = () => true,
) {
  if (typeof IntersectionObserver === 'undefined' ||
      !document.head.querySelector('meta[name="fsus-article-read-proof"][content="enabled"]')) return
  let requested = false

  const request = new AbortController()
  const { signal } = request
  let intersecting = false
  let challenge: Awaited<ReturnType<typeof requestArticleReadChallenge>> | undefined
  let visibleSince: number | undefined
  let elapsed = 0
  let timer: ReturnType<typeof setTimeout> | undefined
  let submitted = false

  function pause(now: number) {
    if (visibleSince === undefined) return
    elapsed += Math.max(0, now - visibleSince)
    visibleSince = undefined
  }

  function readIntersection(entries: IntersectionObserverEntry[]) {
    for (const entry of entries) {
      intersecting = entry.isIntersecting && entry.intersectionRatio > 0
      if (!intersecting) pause(entry.time)
    }
  }

  function update() {
    clearTimeout(timer)
    if (signal.aborted || submitted || !current()) return

    readIntersection(observer.takeRecords())
    const now = performance.now()
    if (!intersecting || document.visibilityState !== 'visible') {
      pause(now)
      return
    }

    if (!challenge) {
      if (requested || !claimChallenge()) return
      requested = true
      void requestArticleReadChallenge(id, publication, signal).then(result => {
        if (signal.aborted) return
        challenge = result
        update()
      }).catch(() => undefined)
      return
    }

    visibleSince ??= now
    const dwell = elapsed + now - visibleSince
    const remaining = challenge.minDwellMs + submissionClockMarginMs - dwell
    if (remaining > 0) {
      timer = setTimeout(update, Math.ceil(remaining))
      return
    }

    submitted = true
    const { ticket } = challenge
    challenge = undefined
    stopObserving()
    void submitArticleReadProof(id, publication, ticket, Math.floor(dwell), signal).catch(() => undefined)
  }

  const observer = new IntersectionObserver(entries => {
    readIntersection(entries)
    update()
  }, { threshold: [0, Number.EPSILON] })

  function stopObserving() {
    clearTimeout(timer)
    observer.disconnect()
    document.removeEventListener('visibilitychange', update)
  }

  function stop() {
    stopObserving()
    challenge = undefined
    window.removeEventListener('pagehide', stop)
    request.abort()
  }

  window.addEventListener('pagehide', stop, { once: true })
  document.addEventListener('visibilitychange', update)
  observer.observe(element)
  return stop
}
