import { api } from '../contracts/client'
import { fetchPublicArticleMedia, type PublicArticleImage } from '../contracts/published-media'
import type { TaxonomyKind, TaxonomyMetadata } from '../contracts/taxonomy-client'
import { isSitePageSlug, preloadSitePage } from './sitePageEntry'

type PublicRoute = { name: unknown; params: Record<string, unknown>; query: Record<string, unknown> }
type ListingScope = 'home' | 'archive'
type ListingResult = Awaited<ReturnType<typeof api.publicList>>
type PreloadedListing<T> = { value: Promise<T | undefined>; lifetime?: AbortController }
type InitialListing = PreloadedListing<ListingResult> & { scope: ListingScope; page: number }
type ArticleDetail = Awaited<ReturnType<typeof api.publicArticle>>
type ServerReading = {
  body: HTMLElement
  focused?: HTMLElement
  selected?: [Node, number, Node, number]
  scrolled?: { element: HTMLElement; top: number }
}
type ArticlePrefetch = {
  route: PublicRoute
  lifetime: AbortController
  value: Promise<{ detail: ArticleDetail; images?: Promise<readonly PublicArticleImage[]> }>
  resolved?: ArticleDetail
  serverReading?: ServerReading
}
type InitialTaxonomy = PreloadedListing<{ metadata: TaxonomyMetadata; result: ListingResult }> & {
  kind: TaxonomyKind
  id: number
  page: number
}

let listing: InitialListing | undefined
let pendingArticle: ArticlePrefetch | undefined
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

export function cancelPublicArticlePrefetch(route?: PublicRoute) {
  if (!pendingArticle || (route && pendingArticle.route !== route)) return
  pendingArticle.lifetime.abort()
  pendingArticle = undefined
}

export function rebindPublicArticlePrefetch(from: PublicRoute, to: PublicRoute) {
  if (pendingArticle?.route === from) pendingArticle.route = to
}

export async function loadArticleMedia(detail: ArticleDetail, signal: AbortSignal) {
  const bounded = AbortSignal.any([signal, AbortSignal.timeout(5_000)])
  return fetchPublicArticleMedia(detail.id, detail.publication, bounded)
}

export function startPublicArticlePrefetch(route: PublicRoute) {
  if (pendingArticle?.route === route) return
  cancelPublicArticlePrefetch()
  const id = Number(route.params.id)
  const lifetime = new AbortController()
  const value = api.publicArticle(id, lifetime.signal).then(detail => {
    const images = detail.id === id && detail.hasPublishedMedia && !lifetime.signal.aborted
      ? loadArticleMedia(detail, lifetime.signal)
      : undefined
    // Media may fail before the route activates. The view handles its error on takeover.
    void images?.catch(() => {})
    return { detail, images }
  })
  const prefetch: ArticlePrefetch = { route, lifetime, value }
  pendingArticle = prefetch
  // A failed detail can arrive while the route component is still loading.
  void value.then(({ detail }) => { prefetch.resolved = detail }, () => {})
}

function waitForArticlePrefetch(route: PublicRoute, budget: AbortSignal) {
  if (budget.aborted || pendingArticle?.route !== route) return
  const { value } = pendingArticle
  // The transition deadline releases the router. The view can still claim the request.
  return new Promise<void>(resolve => {
    const finish = () => {
      budget.removeEventListener('abort', finish)
      resolve()
    }
    budget.addEventListener('abort', finish, { once: true })
    void value.then(finish, finish)
  })
}

async function fetchPublicRoute(
  route: PublicRoute,
  signal: AbortSignal,
  lifetime?: AbortController,
) {
  listing = undefined
  taxonomy = undefined
  try {
    if ((route.name === 'home' || route.name === 'archive') && pageNumber(route.query.page) === 1 && !route.query.cursor) {
      const request = api.publicList(1, 10, signal, { archive: route.name === 'archive' })
      const value = lifetime ? request : preloadedValue(request, signal)
      listing = { scope: route.name, page: 1, value, lifetime }
      await value
    } else if (route.name === 'article') {
      await waitForArticlePrefetch(route, signal)
    } else if ((route.name === 'category' || route.name === 'tag') && pageNumber(route.query.page) === 1 && !route.query.cursor) {
      const id = Number(route.params.id)
      const kind = route.name
      const request = import('../contracts/taxonomy-client').then(({ taxonomyArticles, taxonomyMetadata }) =>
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

export async function preloadPublicEntry(route: PublicRoute) {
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
  startPublicArticlePrefetch(route)
  await fetchPublicRoute(route, AbortSignal.timeout(2_500))
}

export async function preloadPublicRoute(route: PublicRoute, signal: AbortSignal) {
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

export function captureInitialArticleBody(route: PublicRoute) {
  const prefetch = pendingArticle
  if (!prefetch || prefetch.route !== route) return
  const value = prefetch.resolved
  if (!value || value.id !== Number(route.params.id)) return
  const body = document.querySelector<HTMLElement>('#app > .public-initial > main > article > [data-fsus-article-read-body]')
  if (body?.dataset.fsusArticleVersion !== `${value.id}:${value.publication}:${value.revision}`) return

  // Keep the already parsed server DOM only for the publication accepted by AEDS.
  const active = document.activeElement
  const focused = active instanceof HTMLElement && (body.contains(active) || active === body.closest('main'))
    ? active : undefined
  const retained: ServerReading = { body, focused }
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
  prefetch.serverReading = retained
}

export function readInitialArticle(route: PublicRoute, signal: AbortSignal) {
  if (!pendingArticle || pendingArticle.route !== route) return
  const { value, lifetime, serverReading } = pendingArticle
  pendingArticle = undefined
  // The watcher cancels both detail and media when the view stops using this article.
  const abort = () => lifetime.abort(signal.reason)
  if (signal.aborted) abort()
  else signal.addEventListener('abort', abort, { once: true })
  return { value, serverReading }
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
