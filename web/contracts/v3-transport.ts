import { ApiError, decodeApiError, decodeFrame, encodeFrame, ProtocolError } from './aeds.ts';
import { collectBounded } from './bounded-stream.ts';
import { FrameType, WireHeader, WireLimits } from './wire.generated.ts';

const AEDS_CONTENT_TYPE = 'application/octet-stream';
const utf8Encoder = new TextEncoder();
const utf8Decoder = new TextDecoder();

export type V3RequestOptions = Readonly<{
  signal?: AbortSignal;
  credentials?: RequestCredentials;
  headers?: HeadersInit;
  keepalive?: boolean;
}>;

export function encodeV3JsonFrame(payload: unknown): Uint8Array<ArrayBuffer> {
  const bytes = utf8Encoder.encode(JSON.stringify(payload ?? {}));
  return encodeFrame(FrameType.EmptySuccess, bytes);
}

export async function v3Request<T>(
  method: 'GET' | 'POST' | 'PUT' | 'DELETE',
  path: string,
  body?: unknown,
  options?: V3RequestOptions,
): Promise<T> {
  const headers = new Headers(options?.headers);
  headers.set('Accept', AEDS_CONTENT_TYPE);
  let requestBody: Uint8Array<ArrayBuffer> | undefined;
  if (body !== undefined) {
    headers.set('Content-Type', AEDS_CONTENT_TYPE);
    requestBody = encodeV3JsonFrame(body);
  }
  const init: RequestInit = {
    method,
    credentials: options?.credentials ?? 'same-origin',
    redirect: 'error',
    headers,
    keepalive: options?.keepalive ?? false,
  };
  if (requestBody) init.body = requestBody;
  if (options?.signal) init.signal = options.signal;

  const response = await fetch(path, init);
  const contentType = response.headers.get('Content-Type')?.split(';')[0].trim() ?? '';
  if (contentType !== AEDS_CONTENT_TYPE) {
    if (!response.ok) throw new ApiError(response.statusText || 'Request failed', response.status);
    throw new ProtocolError('Expected an AEDS binary response');
  }
  if (!response.body) throw new ProtocolError('Missing AEDS response body');
  const raw = await collectBounded(
    response.body,
    WireHeader.HeaderSize + WireLimits.MaxPayloadBytes,
    'AEDS response exceeds its byte limit',
    { allowLargerBacking: true },
  );
  const frame = decodeFrame(raw);
  if (frame.type === FrameType.ApiError) throw decodeApiError(frame.payload, response.status);
  if (!response.ok || frame.type !== FrameType.EmptySuccess) {
    throw new ProtocolError('Unexpected AEDS response frame');
  }
  const text = utf8Decoder.decode(frame.payload);
  return (text.length > 0 ? JSON.parse(text) : {}) as T;
}

export async function v3DownloadBlob(
  path: string,
  accept: string,
  signal?: AbortSignal,
): Promise<{ blob: Blob; filename: string }> {
  const response = await fetch(path, {
    method: 'GET',
    credentials: 'same-origin',
    redirect: 'error',
    headers: { Accept: accept },
    ...(signal ? { signal } : {}),
  });
  if (!response.ok) {
    const ct = response.headers.get('Content-Type')?.split(';')[0].trim() ?? '';
    if (ct === AEDS_CONTENT_TYPE && response.body) {
      const raw = await collectBounded(
        response.body,
        WireHeader.HeaderSize + WireLimits.MaxPayloadBytes,
        'AEDS response exceeds its byte limit',
        { allowLargerBacking: true },
      );
      const frame = decodeFrame(raw);
      if (frame.type === FrameType.ApiError) throw decodeApiError(frame.payload, response.status);
    }
    throw new ApiError(response.statusText || 'Download failed', response.status);
  }
  const disposition = response.headers.get('Content-Disposition') ?? '';
  const match = disposition.match(/filename="?([^";]+)"?/i);
  return {
    blob: await response.blob(),
    filename: match?.[1] ?? 'download',
  };
}

export async function v3UploadRaw<T>(
  path: string,
  bytes: Uint8Array<ArrayBuffer>,
  contentType: string,
  signal?: AbortSignal,
): Promise<T> {
  const response = await fetch(path, {
    method: 'POST',
    credentials: 'same-origin',
    redirect: 'error',
    headers: {
      Accept: AEDS_CONTENT_TYPE,
      'Content-Type': contentType,
    },
    body: bytes,
    ...(signal ? { signal } : {}),
  });
  const ct = response.headers.get('Content-Type')?.split(';')[0].trim() ?? '';
  if (ct !== AEDS_CONTENT_TYPE || !response.body) {
    if (!response.ok) throw new ApiError(response.statusText || 'Upload failed', response.status);
    throw new ProtocolError('Expected an AEDS binary response');
  }
  const raw = await collectBounded(
    response.body,
    WireHeader.HeaderSize + WireLimits.MaxPayloadBytes,
    'AEDS response exceeds its byte limit',
    { allowLargerBacking: true },
  );
  const frame = decodeFrame(raw);
  if (frame.type === FrameType.ApiError) throw decodeApiError(frame.payload, response.status);
  if (!response.ok || frame.type !== FrameType.EmptySuccess) {
    throw new ProtocolError('Unexpected AEDS response frame');
  }
  return JSON.parse(utf8Decoder.decode(frame.payload)) as T;
}
