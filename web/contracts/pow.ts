import { ProtocolError, toHex } from './binary.ts';
import { post, request } from './internal/http.ts';
import { decodePowChallenge, encodePowProof, type PowChallenge } from './pow-codec.ts';
import {
  createPowScheduler,
  MAX_ACTIVE_POW_WORKERS,
  MAX_IDLE_POW_WORKERS,
  MAX_QUEUED_POW_TASKS,
  POW_WORKER_IDLE_MS,
  PowWorkerScheduler,
  type PowSchedulerOptions,
  type PowSchedulerSnapshot,
  type PowWorkerLike,
  type PowWorkerTask,
} from './pow-scheduler.ts';
import { FrameType, WireHeaders, WireLimits } from './wire-constants.generated.ts';

export {
  createPowScheduler,
  decodePowChallenge,
  encodePowProof,
  MAX_ACTIVE_POW_WORKERS,
  MAX_IDLE_POW_WORKERS,
  MAX_QUEUED_POW_TASKS,
  POW_WORKER_IDLE_MS,
  PowWorkerScheduler,
  type PowChallenge,
  type PowSchedulerOptions,
  type PowSchedulerSnapshot,
  type PowWorkerLike,
  type PowWorkerTask,
};

export type ScopedPowRequest<T> = {
  challengePath: string;
  submitPath: string;
  expected: FrameType;
  decode: (payload: Uint8Array, headers: Headers) => T;
  body: Uint8Array<ArrayBuffer>;
  signal: AbortSignal;
  method?: 'POST' | 'PUT';
  headers?: HeadersInit;
  submitHeaders?: HeadersInit;
};

const defaultPowScheduler = createPowScheduler({
  createWorker: () => new Worker(new URL('./pow.worker.ts', import.meta.url), { type: 'module' }),
});

async function loadSharedSha384WasmModule(): Promise<WebAssembly.Module | undefined> {
  if (typeof WebAssembly === 'undefined') return undefined;
  try {
    const { getPqWasmModule } = await import('./pq-crypto.generated.ts');
    return await getPqWasmModule();
  } catch {
    return undefined;
  }
}

async function loadSharedSha256WasmModule(): Promise<WebAssembly.Module | undefined> {
  if (typeof WebAssembly === 'undefined') return undefined;
  try {
    const { getWasmAccelModule } = await import('./wasm-accel.ts');
    return (await getWasmAccelModule()) ?? undefined;
  } catch {
    return undefined;
  }
}

function solvePowWithLoader(
  task: PowWorkerTask,
  algorithm: 'sha384' | 'sha256',
  loadModule: () => Promise<WebAssembly.Module | undefined>,
  timeoutMs: number,
  signal?: AbortSignal,
): Promise<string> {
  return defaultPowScheduler.solve(task, algorithm, loadModule, timeoutMs, signal);
}

export function solveSha384PowInWorker(
  task: PowWorkerTask,
  timeoutMs: number,
  signal?: AbortSignal,
): Promise<string> {
  return solvePowWithLoader(task, 'sha384', loadSharedSha384WasmModule, timeoutMs, signal);
}

export function solvePowInWorker(
  task: PowWorkerTask,
  timeoutMs: number,
  signal?: AbortSignal,
): Promise<string> {
  const algorithm = task.algorithm ?? 'sha384';
  return solvePowWithLoader(
    task,
    algorithm,
    algorithm === 'sha256' ? loadSharedSha256WasmModule : loadSharedSha384WasmModule,
    timeoutMs,
    signal,
  );
}

export function solveScopedPow(challenge: PowChallenge, clientNonce: string, signal: AbortSignal): Promise<string> {
  if (!/^[A-Fa-f0-9]{32}$/.test(challenge.salt) || !/^[A-Za-z0-9_-]{64}$/.test(challenge.signature) ||
      !/^[A-Fa-f0-9]{32}$/.test(clientNonce) || challenge.difficulty !== WireLimits.PowChallengeDifficulty)
    throw new ProtocolError('Unsupported security challenge');
  return solveSha384PowInWorker(
    { salt: challenge.salt, difficulty: challenge.difficulty, clientNonce, algorithm: 'sha384' },
    WireLimits.PowWorkerMilliseconds,
    signal,
  );
}

function requirePowRoute(route: string): void {
  if (!route || !route.trim()) throw new ProtocolError('Missing PoW route.');
}

function withHeaders(base: HeadersInit | undefined, extra?: HeadersInit): Headers {
  const merged = new Headers(base);
  if (extra) new Headers(extra).forEach((value, key) => merged.set(key, value));
  return merged;
}

export function createPowClientNonce(): string {
  return toHex(crypto.getRandomValues(new Uint8Array(16)));
}

export function powProofHeaders(proof: string): Record<string, string> {
  if (!proof || proof.length > WireLimits.PowProofHeaderChars) throw new ProtocolError('Invalid PoW proof');
  return { [WireHeaders.PowProof]: proof };
}

export async function proveScopedPow(
  challengePath: string,
  body: Uint8Array<ArrayBuffer>,
  signal: AbortSignal,
  headers?: HeadersInit,
): Promise<string> {
  requirePowRoute(challengePath);
  signal.throwIfAborted();
  const clientNonce = createPowClientNonce();
  const challengeHeaders = withHeaders(headers);
  challengeHeaders.delete(WireHeaders.PowProof);
  challengeHeaders.set(WireHeaders.PowClientNonce, clientNonce);
  const challenge = await post(challengePath, FrameType.PowChallenge, decodePowChallenge,
    signal, body, challengeHeaders);
  signal.throwIfAborted();
  const nonce = await solveScopedPow(challenge, clientNonce, signal);
  signal.throwIfAborted();
  return encodePowProof(challenge, nonce, clientNonce);
}

export async function requestWithScopedPow<T>(options: ScopedPowRequest<T>): Promise<T> {
  const { challengePath, submitPath, expected, decode, body, signal, method = 'POST', headers, submitHeaders } = options;
  requirePowRoute(challengePath);
  requirePowRoute(submitPath);
  signal.throwIfAborted();
  const proof = await proveScopedPow(challengePath, body, signal, headers);
  signal.throwIfAborted();
  const finalHeaders = withHeaders(headers, submitHeaders);
  finalHeaders.delete(WireHeaders.PowClientNonce);
  finalHeaders.set(WireHeaders.PowProof, proof);
  return request(submitPath, expected, decode, signal, method, body, finalHeaders);
}
