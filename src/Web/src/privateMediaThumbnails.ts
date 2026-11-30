import { shallowReactive } from 'vue'
import { privateMediaHref } from '../../Contracts/private-media'

export type ThumbnailState = 'loading' | 'ready' | 'error'

// Keep well below the server private-media-read concurrency limit (4)
// so full-size preview loads and concurrent tabs never contend with thumbnails.
const maxConcurrentReads = 2

export function createPrivateMediaThumbnails() {
  const urls = shallowReactive<Record<string, string>>({})
  const states = shallowReactive<Record<string, ThumbnailState>>({})
  const queue: string[] = []
  const queued = new Set<string>()
  const active = new Map<string, AbortController>()
  const observed = new Map<Element, string>()
  const elementById = new Map<string, Element>()
  let sessionAbort = new AbortController()
  let disposed = false
  let observer: IntersectionObserver | undefined

  function ensureObserver(): IntersectionObserver | undefined {
    if (disposed || typeof IntersectionObserver !== 'function') return undefined
    observer ??= new IntersectionObserver(entries => {
      for (const entry of entries) {
        if (!entry.isIntersecting) continue
        const id = observed.get(entry.target)
        observer?.unobserve(entry.target)
        observed.delete(entry.target)
        if (id) {
          if (elementById.get(id) === entry.target) elementById.delete(id)
          enqueue(id)
        }
      }
    }, { rootMargin: '200px' })
    return observer
  }

  function observe(id: string, element: Element | null) {
    if (disposed) return
    const previous = elementById.get(id)
    if (previous && previous !== element) {
      observer?.unobserve(previous)
      observed.delete(previous)
      elementById.delete(id)
    }
    if (!element || states[id] === 'ready' || states[id] === 'loading' || queued.has(id)) return
    const io = ensureObserver()
    if (!io) {
      enqueue(id)
      return
    }
    observed.set(element, id)
    elementById.set(id, element)
    io.observe(element)
  }

  function enqueue(id: string) {
    if (disposed || states[id] === 'ready' || states[id] === 'loading' || queued.has(id)) return
    queued.add(id)
    queue.push(id)
    drain()
  }

  function drain() {
    while (!disposed && active.size < maxConcurrentReads && queue.length > 0) {
      const id = queue.shift()!
      queued.delete(id)
      if (states[id] === 'ready' || active.has(id)) continue
      void fetchThumbnail(id)
    }
  }

  async function fetchThumbnail(id: string) {
    const controller = new AbortController()
    const signal = AbortSignal.any([sessionAbort.signal, controller.signal])
    active.set(id, controller)
    states[id] = 'loading'
    try {
      const response = await fetch(privateMediaHref(id), {
        credentials: 'same-origin',
        cache: 'no-store',
        signal,
      })
      if (signal.aborted) return
      if (!response.ok) {
        states[id] = 'error'
        return
      }
      const blob = await response.blob()
      if (signal.aborted) return
      const objectUrl = URL.createObjectURL(blob)
      const previous = urls[id]
      if (previous) URL.revokeObjectURL(previous)
      urls[id] = objectUrl
      states[id] = 'ready'
    } catch {
      if (!signal.aborted) states[id] = 'error'
    } finally {
      if (active.get(id) === controller) active.delete(id)
      drain()
    }
  }

  function evict(id: string) {
    if (queued.delete(id)) {
      const index = queue.indexOf(id)
      if (index !== -1) queue.splice(index, 1)
    }
    const inflight = active.get(id)
    if (inflight) {
      inflight.abort()
      active.delete(id)
    }
    const element = elementById.get(id)
    if (element) {
      observer?.unobserve(element)
      observed.delete(element)
      elementById.delete(id)
    }
    const url = urls[id]
    if (url) {
      URL.revokeObjectURL(url)
      delete urls[id]
    }
    delete states[id]
  }

  function prune(validIds: ReadonlySet<string>) {
    for (const id of Object.keys(states)) {
      if (!validIds.has(id)) evict(id)
    }
  }

  function reset() {
    sessionAbort.abort()
    sessionAbort = new AbortController()
    queue.length = 0
    queued.clear()
    for (const controller of active.values()) controller.abort()
    active.clear()
    observer?.disconnect()
    observer = undefined
    observed.clear()
    elementById.clear()
    for (const id of Object.keys(urls)) {
      URL.revokeObjectURL(urls[id])
      delete urls[id]
    }
    for (const id of Object.keys(states)) delete states[id]
  }

  function dispose() {
    disposed = true
    reset()
  }

  return { urls, states, observe, evict, prune, reset, dispose }
}
