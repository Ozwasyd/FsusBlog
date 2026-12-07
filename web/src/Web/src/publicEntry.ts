import { api } from '../../Contracts/client'
import { fetchPublicArticleMedia, type PublicArticleImage } from '../../Contracts/published-media'
import type { TaxonomyKind, TaxonomyMetadata } from '../../Contracts/taxonomy-client'
import { isSitePageSlug, preloadSitePage } from './sitePageEntry'

type ListingScope = 'home' | 'archive'
type ListingResult = Awaited<ReturnType<typeof api.publicList>>
type PreloadedListing<T> = { value: Promise<T | undefined>; lifetime?: AbortController }
type InitialListing = PreloadedListing<ListingResult> & { scope: ListingScope; page: number }
type InitialArticle = {
  value: Awaited<ReturnType<typeof api.publicArticle>>
  images?: readonly PublicArticleImage[]
  serverReading?: {
    body: HTMLElement
    focused?: HTMLElement
    selected?: [Node, number, Node, number]
    scrolled?: { element: HTMLElement; top: number }
  }
}
type InitialTaxonomy = PreloadedListing<{ metadata: TaxonomyMetadata; result: ListingResult }> & {
  kind: TaxonomyKind
  id: number
  page: number
}

let listing: InitialListing | undefined
let article: InitialArticle | undefined
let taxonomy: InitialTaxonomy | undefined
let initialListingLifetime: AbortController | undefined

export function pageNumber(input: unknown): number {
  const value = typeof input === 'string' ? Number(input) : 1
  return Number.isSafeInteger(value) && value > 0 && value <= 2_147_483_647 ? value : 1
}

function preloadedValue<T>(request: Promise<T>, signal: AbortSignal): Promise<T | undefined> {
  return request.then(value => signal.aborted ? undefined : value, () => undefined)
}

export function cancelInitialPublicListing() {
  initialListingLifetime?.abort()
  initialListingLifetime = undefined
}

function consumeListing<T>({ value, lifetime }: PreloadedListing<T>, signal: AbortSignal) {
  if (!lifetime) return value
  // The view owns cancellation once it claims the request started by the router.
  if (initialListingLifetime === lifetime) initialListingLifetime = undefined
  const abort = () => lifetime.abort(signal.reason)
  if (signal.aborted) abort()
  else signal.addEventListener('abort', abort, { once: true })
  return value.finally(() => signal.removeEventListener('abort', abort))
}

async function fetchPublicRoute(
  route: { name: unknown; params: Record<string, unknown>; query: Record<string, unknown> },
  signal: AbortSignal,
  lifetime?: AbortController,
) {
  listing = undefined
  article = undefined
  taxonomy = undefined
  try {
    if ((route.name === 'home' || route.name === 'archive') && pageNumber(route.query.page) === 1 && !route.query.cursor) {
      const request = api.publicList(1, 10, signal, { archive: route.name === 'archive' })
      const value = lifetime ? request : preloadedValue(request, signal)
      listing = { scope: route.name, page: 1, value, lifetime }
      await value
    } else if (route.name === 'article') {
      const id = Number(route.params.id)
      const value = await api.publicArticle(id, signal)
      if (signal.aborted || value.id !== id) return
      const next: InitialArticle = { value }
      if (value.hasPublishedMedia) {
        const images = await fetchPublicArticleMedia(id, value.publication, signal)
        if (!signal.aborted) next.images = images
      }
      if (!signal.aborted) article = next
    } else if ((route.name === 'category' || route.name === 'tag') && pageNumber(route.query.page) === 1 && !route.query.cursor) {
      const id = Number(route.params.id)
      const kind = route.name
      const request = import('../../Contracts/taxonomy-client').then(({ taxonomyArticles, taxonomyMetadata }) =>
        Promise.all([
          taxonomyMetadata(kind, id, signal),
          taxonomyArticles(kind, id, 1, 10, signal),
        ]).then(([metadata, result]) => ({ metadata, result })))
      const value = lifetime ? request : preloadedValue(request, signal)
      taxonomy = { kind, id, page: 1, value, lifetime }
      await value
    } else if (isSitePageSlug(route.name)) {
      await preloadSitePage(route.name, signal)
    }
  } catch {
    // The route owns retry, not-found, and error states after takeover.
  }
}

export async function preloadPublicEntry(route: { name: unknown; params: Record<string, unknown>; query: Record<string, unknown> }) {
  cancelInitialPublicListing()
  const isListing = route.name === 'home' || route.name === 'archive' || route.name === 'category' || route.name === 'tag'
  if (isListing) {
    if (pageNumber(route.query.page) !== 1 || route.query.cursor) return
    const lifetime = new AbortController()
    initialListingLifetime = lifetime
    return fetchPublicRoute(route, lifetime.signal, lifetime)
  }
  if (route.name !== 'article') return
  const entry = document.querySelector('#app')
  if (!entry?.firstElementChild) return
  const serverBody = entry.querySelector('.public-initial [data-fsus-article-read-body]')
  if (serverBody) {
    // Give the server article a frame to paint before warming the shared runtime.
    requestAnimationFrame(() => requestAnimationFrame(() => {
      if (serverBody.isConnected)
        void import('@ozwasyd/fsusui/wasm').then(({ initMarkdownRuntime }) => initMarkdownRuntime()).catch(() => {})
    }))
  }
  await fetchPublicRoute(route, AbortSignal.timeout(2_500))
}

export async function preloadPublicRoute(
  route: { name: unknown; params: Record<string, unknown>; query: Record<string, unknown> },
  signal: AbortSignal,
) {
  await fetchPublicRoute(route, signal)
}

const readingBlocks = 'p,li,h1,h2,h3,h4,h5,h6,pre,th,td,blockquote'
export function visibleReadingBlock(body: HTMLElement): HTMLElement | undefined {
  const rect = body.getBoundingClientRect()
  if (rect.top >= 0 || rect.bottom <= 0) return
  const point = document.elementFromPoint(rect.left + rect.width / 2, Math.min(innerHeight / 2, rect.bottom - 1))
  const block = point?.closest<HTMLElement>(readingBlocks)
  return block && body.contains(block) ? block : body
}

export function captureInitialArticleBody(id: unknown) {
  const initial = article
  if (!initial || initial.value.id !== Number(id)) return
  const { value } = initial
  const body = document.querySelector<HTMLElement>('#app > .public-initial > main > article > [data-fsus-article-read-body]')
  if (body?.dataset.fsusArticleVersion !== `${value.id}:${value.publication}:${value.revision}`) return

  // Keep the already parsed server DOM only for the publication accepted by AEDS.
  const active = document.activeElement
  const focused = active instanceof HTMLElement && (body.contains(active) || active === body.closest('main'))
    ? active : undefined
  const retained: NonNullable<InitialArticle['serverReading']> = { body, focused }
  const selection = document.getSelection()
  if (selection && !selection.isCollapsed && selection.anchorNode && selection.focusNode &&
      body.contains(selection.anchorNode) && body.contains(selection.focusNode)) {
    // A live Range collapses when Vue removes the original app subtree.
    retained.selected = [selection.anchorNode, selection.anchorOffset, selection.focusNode, selection.focusOffset]
  }
  if (window.scrollY > 0) {
    const element = visibleReadingBlock(body) ?? body
    retained.scrolled = { element, top: element.getBoundingClientRect().top }
  }
  initial.serverReading = retained
}

export function readInitialArticle(id: number) {
  const value = article
  article = undefined
  return value?.value.id === id ? value : undefined
}

export function readInitialListing(page: number, scope: ListingScope, signal: AbortSignal) {
  const value = listing
  listing = undefined
  return value?.page === page && value.scope === scope ? consumeListing(value, signal) : undefined
}

export function readInitialTaxonomy(kind: TaxonomyKind, id: number, page: number, signal: AbortSignal) {
  const value = taxonomy
  taxonomy = undefined
  return value?.kind === kind && value.id === id && value.page === page ? consumeListing(value, signal) : undefined
}
