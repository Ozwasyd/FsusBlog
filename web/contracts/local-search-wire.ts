import { ApiError, decodeApiError, decodeFrame, ProtocolError } from './aeds.ts';
import { ByteView, decodeUtf8 } from './binary.ts';
import { collectBounded } from './bounded-stream.ts';
import type { ArticleCard } from './public-articles.ts';
import { FrameType, WireHeaders, WireLayouts as L, WireLimits as Limit, WireRoutes } from './wire-constants.generated.ts';

export type PublicSearchSort = 'relevance' | 'latest';
export type PersistedCompactCorpus = Readonly<{ generation: string; pages: readonly Uint8Array[] }>;
export interface CompactSearchStorage {
  load(signal?: AbortSignal): Promise<PersistedCompactCorpus | undefined>;
  save(corpus: PersistedCompactCorpus, signal?: AbortSignal): Promise<void>;
  discard(generation: string, signal?: AbortSignal): Promise<void>;
}
export type LocalSearchDecodedResult = { items: ArticleCard[]; total: number; nextCursor: null };

type Taxon = ArticleCard['category'];

const failWire = (field: string): never => { throw new ProtocolError(`Invalid local search ${field}`); };
function requireWire(condition: boolean, field: string): asserts condition {
  if (!condition) failWire(field);
}

const openBytes = (data: Uint8Array) => new ByteView(data, failWire);

function coordinates(bytes: ByteView, offset: number) {
  const revision = bytes.i64(offset);
  const revisionNo = bytes.u32(offset + 8);
  const publication = bytes.i64(offset + 12);
  const publicationNo = bytes.u32(offset + 20);
  requireWire(revision > 0n && publication > 0n && revisionNo > 0 && revisionNo <= 0x7fffffff &&
    publicationNo > 0 && publicationNo <= 0x7fffffff, 'publication coordinates');
  return { revision, revisionNo, publication, publicationNo };
}

function text(bytes: ByteView, start: number, offset: number, length: number, end: number, limit: number) {
  requireWire(length <= limit && start + offset + length <= end, 'string slice');
  return decodeUtf8(bytes.sub(start + offset, start + offset + length));
}

function isAsciiString(value: string): boolean {
  for (let i = 0; i < value.length; i++) {
    if (value.charCodeAt(i) >= 0x80) return false;
  }
  return true;
}

export function normalizePublicSearchSort(value: unknown): PublicSearchSort {
  return value === 'latest' ? 'latest' : 'relevance';
}

export function normalizeLocalSearchQuery(query: string): string | undefined {
  if (query.length > Limit.SearchQueryChars) return undefined;
  if (isAsciiString(query)) return query;
  const normalized = query.normalize('NFKC');
  return normalized.length <= Limit.SearchQueryChars ? normalized : undefined;
}

export function decodeLocalSearchResult(payload: Uint8Array): LocalSearchDecodedResult {
  try {
    return parseLocalSearchResult(payload);
  } catch (error) {
    if (error instanceof RangeError) throw new ProtocolError('Truncated local search result');
    throw error;
  }
}

function parseLocalSearchResult(payload: Uint8Array): LocalSearchDecodedResult {
  const b = openBytes(payload);
  const total = b.u32(8);
  const count = b.u32(12);
  const tags = b.u32(16);
  const blob = b.u32(20);
  requireWire(b.u32(0) === L.SearchResultMagic && b.u32(4) === L.SearchArtifactVersion &&
    count <= Math.min(total, 100) && tags === L.SearchResultHeaderSize + count * L.SearchResultRecordSize &&
    blob >= tags && blob <= b.length && (blob - tags) % L.SearchResultTagRecordSize === 0, 'result layout');
  const items: ArticleCard[] = [];
  const ids = new Set<number>();
  let tagIndex = 0;
  let textOffset = 0;
  function readText(at: number, limit: number) {
    const start = b.u32(at);
    const length = b.u32(at + 4);
    requireWire(start === textOffset, 'result string order');
    textOffset += length;
    return text(b, blob, start, length, b.length, limit);
  }
  for (let i = 0; i < count; i++) {
    const at = L.SearchResultHeaderSize + i * L.SearchResultRecordSize;
    const id = b.u32(at);
    const publishedAt = b.timestamp(at + 8, false);
    const name = readText(at + 20, Limit.TaxonomyNameBytes);
    const title = readText(at + 28, Limit.TitleBytes);
    const summary = readText(at + 36, 2048);
    const refs = b.u32(at + 48);
    requireWire(id > 0 && id <= 0x7fffffff && !ids.has(id) && title.length > 0 && !title.includes('\0') &&
      b.u32(at + 44) === tagIndex && refs <= Limit.TaxonomyTagCount &&
      tags + (tagIndex + refs) * L.SearchResultTagRecordSize <= blob, 'result identity or tags');
    ids.add(id);
    const articleTags: Taxon[] = [];
    for (let j = 0; j < refs; j++) {
      const tagAt = tags + tagIndex++ * L.SearchResultTagRecordSize;
      articleTags.push({ id: b.u32(tagAt), name: readText(tagAt + 4, Limit.TaxonomyNameBytes) });
    }
    items.push({
      id, views: b.u32(at + 4), publishedAt, createdAt: publishedAt, updatedAt: null, scheduledPublishAt: null,
      category: { id: b.u32(at + 16), name }, title, summary, tags: articleTags, ...coordinates(b, at + 52),
    });
  }
  requireWire(tags + tagIndex * L.SearchResultTagRecordSize === blob && blob + textOffset === b.length, 'result trailing bytes');
  return { items, total, nextCursor: null };
}

/** Final same-origin visibility check before a worker result is made visible. */
export async function verifySearchGeneration(generation: string, signal?: AbortSignal): Promise<void> {
  const query = new URLSearchParams();
  query.set('generation', generation);
  signal?.throwIfAborted();
  const response = await fetch(`${WireRoutes.PublicSearchCorpus}?${query}`, {
    method: 'HEAD',
    cache: 'no-store',
    credentials: 'omit',
    headers: new Headers({ Accept: 'application/octet-stream' }),
    signal,
  });
  if (!response.ok) {
    if (response.body !== null && response.headers.get('Content-Type')?.split(';')[0] === 'application/octet-stream') {
      const bytes = await collectBounded(response.body, 4096, 'Local search corpus exceeds its byte limit');
      const frame = decodeFrame(bytes, FrameType.ApiError);
      throw decodeApiError(frame.payload, response.status);
    }
    throw new ApiError('Search corpus is unavailable', response.status);
  }
  const current = response.headers.get(WireHeaders.SearchIndexGeneration);
  requireWire(current !== null && /^(0|[1-9][0-9]{0,18})$/.test(current) && current === generation, 'publication generation');
  requireWire(response.status === 204, 'generation response');
  signal?.throwIfAborted();
}
