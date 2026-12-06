import { ApiError, ProtocolError } from '../../Contracts/aeds.ts'
import {
  accumulateGlobalCorpusStats, allocateSinglePrefixWeights, createGlobalCorpusStats, decodeCorpusDocuments,
  encodeLocalSearchResult, finalizeGlobalCorpusStats, planLocalSearchQuery, queryCorpusPage, scoreAdmittedCorpusPageGlobal,
  selectGlobalTieredHits, type PublicSearchSort,
} from '../../Contracts/local-search.ts'
import type { SearchQueryPlan } from '../../Contracts/search-query-plan.ts'
import type { ArticleCard } from '../../Contracts/public-articles.ts'
import {
  wideSearchReadWindowBytes, wideSearchReadWindowPages, withWideSearchStorage, type WideSearchStorage,
  type WideSearchStorageOwner, type WideSearchStorageWindow,
} from './wideSearchStorage.ts'
import {
  fetchWideSearchManifest, fetchWideSearchPage, verifyWideSearchGeneration, verifyWideSearchPageBytes, wideSearchAttemptMs,
  type WideSearchIdentity, type WideSearchManifest, type WideSearchPage,
} from './wideSearchWire.ts'

type Result = { frame: Uint8Array<ArrayBuffer>; identity: WideSearchIdentity | null }
type CachedCorpus = WideSearchStorageOwner & { manifest: WideSearchManifest }
type CorpusWindow = WideSearchStorageWindow & { parts: readonly WideSearchPage[] }
type CachedRanking = {
  corpus: CachedCorpus
  normalizedQuery: string
  sort: PublicSearchSort
  positions: Uint32Array
}

const rowsPerSlot = 256 // Each FSPK page contains at most 200 articles.
const widePrefetchConcurrency = 4
const maxVerifiedPageCacheBytes = 32 * 1024 * 1024 // Cap per-search verified RAM cache at 32 MiB.

function sameIdentity(left: WideSearchIdentity, right: WideSearchIdentity) {
  return left.generation === right.generation && left.digest === right.digest && left.pageCount === right.pageCount
}

function sameOwner(left: WideSearchStorageOwner | undefined, right: WideSearchStorageOwner) {
  return left !== undefined && left.owner === right.owner && left.layout === right.layout
}

function corpusWindows(pages: readonly WideSearchPage[]): CorpusWindow[] {
  const windows: CorpusWindow[] = []
  for (let start = 0; start < pages.length;) {
    let end = start + 1
    let length = pages[start].length
    // A single valid page may exceed the window budget.
    while (end < pages.length && end - start < wideSearchReadWindowPages &&
        length + pages[end].length <= wideSearchReadWindowBytes) {
      length += pages[end].length
      end++
    }
    windows.push({ parts: pages.slice(start, end), length })
    start = end
  }
  return windows
}

function parsePage(bytes: Uint8Array, page: WideSearchPage, terms: readonly number[]) {
  const shard = queryCorpusPage(bytes, terms)
  let last = 0
  for (const id of shard.documents.keys()) last = id
  if (shard.documents.size !== page.documentCount ||
      (shard.documents.keys().next().value ?? 0) !== page.firstArticleId || last !== page.lastArticleId) {
    throw new ProtocolError('Invalid wide search corpus article range')
  }
  return shard
}

type ReadPageBytes = (page: WideSearchPage) => Promise<Uint8Array<ArrayBuffer>>
type ScanPages = (visit: (bytes: Uint8Array<ArrayBuffer>, page: WideSearchPage) => void) => Promise<void>

async function rankPages(
  plan: SearchQueryPlan,
  sort: PublicSearchSort,
  manifest: WideSearchManifest,
  scan: ScanPages,
) {
  // Reserve scratch from the bytes left after retaining the entire pinned corpus.
  const prefixWeights = allocateSinglePrefixWeights(plan, manifest.documentCount,
    maxVerifiedPageCacheBytes - manifest.byteCount)
  let pageIndex = 0
  let rowOffset = 0
  function weightsFor(page: WideSearchPage) {
    if (!prefixWeights) return undefined
    if (manifest.pages[pageIndex] !== page) throw new ProtocolError('Invalid wide search ranking page order')
    pageIndex++
    const start = rowOffset
    rowOffset += page.documentCount
    return prefixWeights.subarray(start, rowOffset)
  }

  // Pass 1: exact corpus-wide statistics across all pages so ranking is invariant to partitioning
  const stats = createGlobalCorpusStats()
  await scan((bytes, page) => accumulateGlobalCorpusStats(bytes, plan, stats, weightsFor(page)))
  finalizeGlobalCorpusStats(stats)

  // Pass 2: concept-aware scoring using global statistics
  pageIndex = 0
  rowOffset = 0
  const hits: { position: number; id: number; publishedAt: number; score: number; tier: 0 | 1 }[] = []
  await scan((bytes, page) => {
    for (const hit of scoreAdmittedCorpusPageGlobal(bytes, plan, stats, weightsFor(page))) {
      hits.push({
        position: (page.number - 1) * rowsPerSlot + hit.row,
        id: hit.id,
        publishedAt: hit.publishedAt,
        score: hit.score,
        tier: hit.tier ?? 0,
      })
    }
  })
  const ordered = selectGlobalTieredHits(hits, plan, sort)
  const positions = new Uint32Array(ordered.length)
  for (let i = 0; i < ordered.length; i++) positions[i] = ordered[i].position
  return positions
}

async function readResults(manifest: WideSearchManifest, positions: Uint32Array, page: number, size: number, read: ReadPageBytes) {
  const start = (page - 1) * size
  const selected = positions.subarray(start, start + size)
  const items = new Array<ArticleCard>(selected.length)
  const needed = new Map<number, { row: number; result: number }[]>()
  for (const [result, position] of selected.entries()) {
    const ordinal = Math.floor(position / rowsPerSlot)
    const selection = needed.get(ordinal) ?? []
    selection.push({ row: position % rowsPerSlot, result })
    needed.set(ordinal, selection)
  }
  const entries = [...needed.entries()]
  const loadedPages = await Promise.all(entries.map(([ordinal]) => read(manifest.pages[ordinal])))
  for (let p = 0; p < entries.length; p++) {
    const [, selection] = entries[p]
    const decoded = decodeCorpusDocuments(loadedPages[p], selection.map(entry => entry.row))
    for (let i = 0; i < selection.length; i++) items[selection[i].result] = decoded[i]
  }
  return encodeLocalSearchResult(items, positions.length)
}

export function createWideSearch() {
  let preferred = false
  let retained: CachedCorpus | undefined
  let ranking: CachedRanking | undefined
  // Retain up to 32 MiB of already-verified pages across consecutive searches of the same
  // generation+digest+owner (strictly consulted only after live verifyWideSearchGeneration succeeds!).
  let retainedVerified: {
    corpus: CachedCorpus
    pages: Map<number, Uint8Array<ArrayBuffer>>
    bytes: number
  } | undefined

  async function forget(storage: WideSearchStorage, corpus: CachedCorpus) {
    if (sameOwner(retained, corpus)) retained = undefined
    if (sameOwner(ranking?.corpus, corpus)) ranking = undefined
    if (sameOwner(retainedVerified?.corpus, corpus)) retainedVerified = undefined
    await storage.discard(corpus)
  }

  async function invalidate(identity: WideSearchIdentity) {
    const corpus = retained
    if (!corpus || !sameIdentity(corpus.manifest, identity)) return
    retained = undefined
    ranking = undefined
    retainedVerified = undefined
    await discardOwned(corpus)
  }

  function discardOwned(corpus: CachedCorpus) {
    return withWideSearchStorage(AbortSignal.timeout(5_000), storage => forget(storage, corpus))
  }

  async function search(
    query: string,
    page: number,
    size: number,
    request: AbortSignal,
    sort: PublicSearchSort = 'relevance',
    onWideAdmission?: () => void,
  ): Promise<Result | undefined> {
    if (!Number.isInteger(page) || page < 1 || page > 10000 || !Number.isInteger(size) || size < 1 || size > 100) {
      throw new ProtocolError('Invalid local search query page')
    }
    const plan = planLocalSearchQuery(query)
    request.throwIfAborted()
    if (plan.isEmpty || plan.isOverlongExactIdentifier) return { frame: encodeLocalSearchResult([], 0), identity: null }

    // Changing the query only cancels scoring and display. The active route owns admission.
    const deadline = Date.now() + wideSearchAttemptMs
    const attempt = AbortSignal.timeout(wideSearchAttemptMs)
    const scoring = AbortSignal.any([request, attempt])
    function check(signal: AbortSignal) {
      signal.throwIfAborted()
      if (Date.now() >= deadline) throw new DOMException('Wide search timed out', 'TimeoutError')
    }

    let manifest: WideSearchManifest
    try {
      manifest = await fetchWideSearchManifest(attempt)
    } catch (error) {
      if (!(error instanceof ApiError) || (error.status !== 404 && error.status !== 503)) throw error
      preferred = false
      return undefined
    }
    preferred = true
    onWideAdmission?.()

    let abandoned: CachedCorpus | undefined
    async function discard(storage: WideSearchStorage, corpus: CachedCorpus) {
      try {
        await forget(storage, corpus)
      } catch {
        abandoned = corpus
      }
    }

    async function run(storage: WideSearchStorage) {
      check(attempt)
      const windows = corpusWindows(manifest.pages)
      const existing = await storage.select(manifest, windows.length)
      // A different tab may have held the lock while the published generation changed.
      try {
        await verifyWideSearchGeneration(manifest, attempt)
      } catch (error) {
        if (existing !== undefined && (error instanceof ProtocolError || error instanceof ApiError &&
            (error.status === 409 || error.status === 404))) {
          await discard(storage, { manifest, ...existing })
        }
        throw error
      }
      check(attempt)
      const owner = existing ?? await storage.begin(manifest, windows.length)
      const corpus: CachedCorpus = { manifest, ...owner }
      let sealed = existing !== undefined
      const reuseVerified = sealed && retainedVerified !== undefined &&
        sameOwner(retainedVerified.corpus, corpus) &&
        sameIdentity(retainedVerified.corpus.manifest, manifest)
      const verifiedPages = reuseVerified ? retainedVerified!.pages : new Map<number, Uint8Array<ArrayBuffer>>()
      let verifiedCacheBytes = reuseVerified ? retainedVerified!.bytes : 0
      if (!reuseVerified) retainedVerified = undefined
      const rememberVerifiedPage = (pageNumber: number, bytes: Uint8Array<ArrayBuffer>) => {
        if (verifiedPages.has(pageNumber) || verifiedCacheBytes + bytes.byteLength > maxVerifiedPageCacheBytes) return
        // A page retained on its own needs a page-sized buffer.
        const retainedPage = bytes.byteLength === bytes.buffer.byteLength ? bytes : bytes.slice()
        verifiedPages.set(pageNumber, retainedPage)
        verifiedCacheBytes += retainedPage.buffer.byteLength
      }
      try {
        if (!sealed && owner.layout === 'packed') {
          const pages = manifest.pages
          const fetchCtrl = new AbortController()
          const fetchSignal = AbortSignal.any([attempt, fetchCtrl.signal])
          const inflight = new Map<number, Promise<Uint8Array<ArrayBuffer>>>()
          let nextToFetch = 0
          const schedulePrefetch = () => {
            while (nextToFetch < pages.length && inflight.size < widePrefetchConcurrency) {
              const part = pages[nextToFetch++]
              const promise = fetchWideSearchPage(manifest, part, fetchSignal)
              // Prevent unhandled rejection noise if an earlier page throws and cancels in-flight prefetches.
              promise.catch(() => {})
              inflight.set(part.number, promise)
            }
          }
          try {
            schedulePrefetch()
            for (const window of windows) {
              const bodies: Uint8Array<ArrayBuffer>[] = []
              for (const part of window.parts) {
                check(attempt)
                const pending = inflight.get(part.number) ?? fetchWideSearchPage(manifest, part, fetchSignal)
                inflight.delete(part.number)
                const bytes = await pending
                schedulePrefetch()
                parsePage(bytes, part, [])
                bodies.push(bytes)
              }
              check(attempt)
              await storage.append(owner, window, bodies)
              for (let i = 0; i < bodies.length; i++) rememberVerifiedPage(window.parts[i].number, bodies[i])
            }
          } finally {
            fetchCtrl.abort()
          }
          await verifyWideSearchGeneration(manifest, attempt)
          check(attempt)
          await storage.seal(owner)
          sealed = true
        }
        retained = corpus
        check(scoring)
        async function verifyStoredPage(part: WideSearchPage, bytes: Uint8Array<ArrayBuffer>, retainPage = true) {
          await verifyWideSearchPageBytes(part, bytes, scoring)
          check(scoring)
          if (retainPage) rememberVerifiedPage(part.number, bytes)
          return bytes
        }
        const read: ReadPageBytes = async part => {
          check(scoring)
          const cached = verifiedPages.get(part.number)
          if (cached) return cached
          const window = windows.find(({ parts }) =>
            part.number >= parts[0].number && part.number < parts[0].number + parts.length)
          if (!window) throw new ProtocolError('Missing wide search page window')
          const [bytes] = await storage.readWindow(owner, window, [part], scoring)
          return await verifyStoredPage(part, bytes)
        }
        const scan: ScanPages = async visit => {
          for (const window of windows) {
            check(scoring)
            const missing: WideSearchPage[] = []
            for (const part of window.parts) if (!verifiedPages.has(part.number)) missing.push(part)
            const loaded = missing.length > 0 ? await storage.readWindow(owner, window, missing, scoring) : []
            const backing = loaded[0]?.buffer
            const backingBytes = backing?.byteLength ?? 0
            const retainWindow = owner.layout === 'packed' && missing.length > 1 &&
              missing.length === window.parts.length && backingBytes === window.length &&
              verifiedCacheBytes + backingBytes <= maxVerifiedPageCacheBytes &&
              loaded.every(bytes => bytes.buffer === backing)
            if (missing.length > 1) {
              // Verify all loaded pages in this window concurrently across WebCrypto SHA-256 workers!
              await Promise.all(missing.map((part, idx) => verifyStoredPage(part, loaded[idx], !retainWindow)))
              check(scoring)
              let offset = 0
              for (const part of window.parts) {
                check(scoring)
                const bytes = verifiedPages.get(part.number) ?? loaded[offset++]
                visit(bytes, part)
              }
            } else {
              let offset = 0
              for (const part of window.parts) {
                check(scoring)
                let bytes = verifiedPages.get(part.number)
                if (!bytes) {
                  bytes = await verifyStoredPage(part, loaded[offset], !retainWindow)
                  offset++
                }
                visit(bytes, part)
              }
            }
            if (retainWindow) {
              // All pages in this backing buffer have now passed their digest checks.
              for (let i = 0; i < missing.length; i++) verifiedPages.set(missing[i].number, loaded[i])
              verifiedCacheBytes += backingBytes
            }
          }
        }
        const cached = ranking
        const current = cached && sameOwner(cached.corpus, corpus) && sameIdentity(cached.corpus.manifest, manifest) &&
          cached.sort === sort && cached.normalizedQuery === plan.normalizedText
          ? cached
          : { corpus, normalizedQuery: plan.normalizedText, sort, positions: await rankPages(plan, sort, manifest, scan) }
        ranking = current
        const frame = await readResults(manifest, current.positions, page, size, read)
        check(scoring)
        if (sealed && verifiedPages.size > 0) {
          retainedVerified = { corpus, pages: verifiedPages, bytes: verifiedCacheBytes }
        }
        const { generation, digest, pageCount } = manifest
        return { frame, identity: { generation, digest, pageCount } }
      } catch (error) {
        const interrupted = request.aborted && error === request.reason || attempt.aborted && error === attempt.reason ||
          error instanceof DOMException && error.name === 'TimeoutError'
        if (!sealed || !interrupted) {
          await discard(storage, corpus)
        }
        throw error
      }
    }

    try {
      return await withWideSearchStorage(attempt, run)
    } finally {
      if (abandoned) await discardOwned(abandoned).catch(() => {})
    }
  }

  return { search, invalidate, prefersWide: () => preferred }
}
