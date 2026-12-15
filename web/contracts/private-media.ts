import { ProtocolError } from './aeds.ts';
import { decodePod, isNonZeroUuid, toHex } from './binary.ts';
import { validSiteSessionId } from './client.ts';
import { post, postEmpty, sessionGet } from './internal/http.ts';
import { FrameType, WireHeaders, WireLayouts, WireLimits, WireRoutes } from './wire-constants.generated.ts';

const minUnixMs = 0;
const maxUnixMs = 253_402_300_799_999; // 9999-12-31T23:59:59.999Z
const formats = new Map<string, PrivateMediaItem['format']>([['image/png', 1], ['image/jpeg', 2], ['image/webp', 3]]);

export interface PrivateMediaItem {
  readonly id: string;
  readonly name: string;
  readonly format: 1 | 2 | 3;
  readonly length: number;
  readonly width: number;
  readonly height: number;
  readonly createdAtMs: number;
}

export interface MediaPage {
  readonly items: readonly PrivateMediaItem[];
  readonly hasMore: boolean;
}

interface UploadManifest { file: File; key: string; digest: string }
export interface MediaUploadState {
  readonly id: string;
  readonly length: number;
  readonly partSize: number;
  readonly expiresAt: number;
  readonly reserved: boolean;
  readonly asset?: string;
  readonly received: readonly number[];
}

export function decodeMediaItems(payload: Uint8Array): MediaPage {
  return decodePod(payload, reader => {
    if (reader.i32() !== WireLayouts.PrivateMediaVersion) throw invalid();
    const hasMore = reader.bool(), count = reader.i32();
    if (count < 0 || count > 50 || (hasMore && count < 50)) throw invalid();
    const items: PrivateMediaItem[] = [], ids = new Set<string>();
    for (let index = 0; index < count; index++) {
      const id = reader.uuid(), format = reader.i32(), length = reader.i32(), width = reader.i32();
      const height = reader.i32(), createdAtMs = Number(reader.i64()), name = reader.text(255);
      if (!isNonZeroUuid(id) || ids.has(id) || (format !== 1 && format !== 2 && format !== 3) || length < 1 || length > WireLimits.PrivateMediaBytes ||
          width < 1 || width > 8192 || height < 1 || height > 8192 || width * height > 16 * 1024 * 1024 ||
          !Number.isSafeInteger(createdAtMs) || createdAtMs < minUnixMs || createdAtMs > maxUnixMs || !name || /[\u0000-\u001f\u007f/\\]/.test(name)) throw invalid();
      ids.add(id);
      items.push({ id, format, length, width, height, createdAtMs, name });
    }
    return { items, hasMore };
  });
}

export function listMedia(before?: PrivateMediaItem, signal?: AbortSignal, current?: string): Promise<MediaPage & { resumable: boolean; webp: boolean }> {
  const query = before ? `?${new URLSearchParams({ before: String(before.createdAtMs), beforeId: before.id })}` : '';
  return sessionGet(WireRoutes.PrivateMediaList + query, FrameType.PrivateMediaItems, (payload, headers) => {
    const flag = headers.get(WireHeaders.PrivateMediaResumable);
    const webp = headers.get(WireHeaders.PrivateMediaWebp);
    if ((flag !== null && flag !== '1') || (webp !== null && webp !== '1')) throw invalid();
    return { ...decodeMediaItems(payload), resumable: flag === '1', webp: webp === '1' };
  }, signal, current);
}

export function uploadMedia(file: File, key: string, signal?: AbortSignal): Promise<PrivateMediaItem> {
  validateFile(file, key);
  const path = `${WireRoutes.PrivateMediaUpload}?${new URLSearchParams({ name: file.name })}`;
  return post(path, FrameType.PrivateMediaItems, payload => uploaded(payload, file), signal, file,
    { [WireHeaders.ClientMutationId]: key, 'Content-Type': file.type });
}

export async function mediaDigest(file: Blob, signal: AbortSignal): Promise<string> {
  if (file.size < 1 || file.size > WireLimits.PrivateMediaBytes) throw invalid();
  signal.throwIfAborted();
  const bytes = await file.arrayBuffer();
  signal.throwIfAborted();
  const hash = await crypto.subtle.digest('SHA-384', bytes);
  signal.throwIfAborted();
  return toHex(new Uint8Array(hash));
}

export function startMediaUpload(input: UploadManifest, current: string, signal: AbortSignal): Promise<MediaUploadState> {
  const { file, key, digest } = input;
  validateFile(file, key);
  const path = `${WireRoutes.PrivateMediaUploadBegin}?${new URLSearchParams({ name: file.name, type: file.type, length: String(file.size) })}`;
  return post(path, FrameType.PrivateMediaUploadState, payload => {
    const upload = decodeMediaUpload(payload);
    if (upload.length !== file.size) throw invalid();
    return upload;
  }, signal, undefined, { ...mediaHeader(current, digest), [WireHeaders.ClientMutationId]: key });
}

export function sendMediaPart(file: File, upload: MediaUploadState, part: number, body: Blob, digest: string,
  current: string, signal: AbortSignal): Promise<MediaUploadState> {
  const offset = part * upload.partSize;
  const path = itemPath(WireRoutes.PrivateMediaUploadPart, upload.id).replace('{part:int}', String(part)) + `?offset=${offset}`;
  return post(path, FrameType.PrivateMediaUploadState, payload => {
    const next = decodeMediaUpload(payload);
    if (next.id !== upload.id || next.length !== file.size || next.partSize !== upload.partSize ||
        next.reserved || !next.received.includes(part)) throw invalid();
    return next;
  }, signal, body, mediaHeader(current, digest));
}

export function finalizeMediaUpload(file: File, upload: MediaUploadState, current: string, signal: AbortSignal): Promise<PrivateMediaItem> {
  return post(itemPath(WireRoutes.PrivateMediaUploadFinalize, upload.id), FrameType.PrivateMediaItems, payload => {
    const value = uploaded(payload, file);
    if (upload.asset && value.id !== upload.asset) throw invalid();
    return value;
  }, signal, undefined, mediaHeader(current));
}

export function cancelMediaUpload(upload: MediaUploadState, current: string, signal: AbortSignal): Promise<void> {
  return postEmpty(itemPath(WireRoutes.PrivateMediaUploadCancel, upload.id), signal, undefined, mediaHeader(current));
}

function decodeMediaUpload(payload: Uint8Array): MediaUploadState {
  return decodePod(payload, reader => {
    const id = reader.uuid(), length = reader.i32(), partSize = reader.i32(), expiresAt = Number(reader.i64());
    const reserved = reader.bool(), asset = reader.bool() ? reader.uuid() : undefined, received = reader.i32s(320);
    const maximum = Math.ceil(length / partSize);
    if (!isNonZeroUuid(id) || length < 1 || length > WireLimits.PrivateMediaBytes || partSize < 65536 || partSize > 2097152 ||
        !Number.isSafeInteger(expiresAt) || expiresAt <= 0 || (asset && (!isNonZeroUuid(asset) || !reserved || received.length)) ||
        received.some((part, index) => part < 0 || part >= maximum || (index > 0 && part <= received[index - 1]))) throw invalid();
    return { id, length, partSize, expiresAt, reserved, asset, received };
  });
}

function mediaHeader(current: string, digest?: string): Record<string, string> {
  if (!validSiteSessionId(current) || (digest !== undefined && !/^[a-f0-9]{96}$/.test(digest))) throw invalid();
  return { [WireHeaders.CurrentSession]: current, ...(digest ? { [WireHeaders.PrivateMediaDigest]: digest } : {}) };
}

function validateFile(file: File, key: string) {
  if (!isNonZeroUuid(key) || file.size < 1 || file.size > WireLimits.PrivateMediaBytes || !formats.has(file.type)) throw invalid();
}

function uploaded(payload: Uint8Array, file: File): PrivateMediaItem {
  const page = decodeMediaItems(payload);
  if (page.hasMore || page.items.length !== 1 || page.items[0].name !== file.name ||
      page.items[0].format !== formats.get(file.type)) throw invalid();
  return page.items[0];
}

export function removeMedia(id: string, signal?: AbortSignal): Promise<void> {
  return postEmpty(itemPath(WireRoutes.PrivateMediaRemove, id), signal);
}

export function privateMediaHref(id: string): string {
  return itemPath(WireRoutes.PrivateMediaRead, id);
}

export function mediaDate(createdAtMs: number): Date {
  return new Date(createdAtMs);
}

function itemPath(route: string, id: string): string {
  if (!isNonZeroUuid(id)) throw invalid();
  return route.replace('{id}', id);
}

const invalid = () => new ProtocolError('Invalid private media data.');
