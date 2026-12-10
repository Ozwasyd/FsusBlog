import { api, ApiError, type PublicSearchV2Page } from '../contracts/client.ts'
import type { PublicSearchSort } from '../contracts/local-search-wire.ts'

export type PublicSearchDisplayResult = PublicSearchV2Page & Readonly<{
  usesCursors: boolean
  restartedFromGenerationChange?: boolean
}>

export const publicSearchTimeoutMs = 15_000

export function readPublicSearchMode(): 'auto' | 'local' | 'server' {
  const value = document.head.querySelector<HTMLMetaElement>('meta[name="fsus-public-search-mode"]')?.content
  return value === 'auto' || value === 'local' ? value : 'server'
}

export async function runServerSearch(
  query: string,
  signal: AbortSignal,
  page: number,
  size: number,
  sort: PublicSearchSort,
  cursor?: string,
): Promise<PublicSearchDisplayResult> {
  signal.throwIfAborted()
  if (page > 1 && !cursor) {
    throw new ApiError('Invalid or expired search cursor.', 400, 'search_cursor_invalid')
  }
  try {
    const result = await api.searchV2(query, signal, { sort, size, cursor })
    signal.throwIfAborted()
    return { ...result, usesCursors: true }
  } catch (error) {
    signal.throwIfAborted()
    if (!(error instanceof ApiError) || error.status !== 409 || error.details !== 'search_generation_changed') throw error
    // Restart from page one within the original request deadline.
    const restarted = await api.searchV2(query, signal, { sort, size })
    signal.throwIfAborted()
    return { ...restarted, usesCursors: true, restartedFromGenerationChange: true }
  }
}

export function runBoundedServerSearch(
  query: string,
  signal: AbortSignal,
  page: number,
  size: number,
  sort: PublicSearchSort,
  cursor?: string,
): Promise<PublicSearchDisplayResult> {
  const timeout = new AbortController()
  const timer = setTimeout(() => timeout.abort(new DOMException('Public search request timed out', 'TimeoutError')),
    publicSearchTimeoutMs)
  return runServerSearch(query, AbortSignal.any([signal, timeout.signal]), page, size, sort, cursor)
    .finally(() => clearTimeout(timer))
}
