import { ProtocolError, toHex } from './binary.ts';
import { post, request } from './internal/http.ts';
import { decodePowChallenge, encodePowProof, type PowChallenge } from './pow-codec.ts';
import { FrameType, WireHeaders, WireLimits } from './wire.generated.ts';

export { decodePowChallenge, encodePowProof, type PowChallenge };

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

export type PowWorkerTask =
  | { salt: string; clientNonce: string; difficulty: number; algorithm?: 'sha384' | 'sha256'; maxNonces?: number; timeoutMs?: number; startNonce?: number; stride?: number }
  | { prefix: string; suffix: string; difficulty: number; algorithm?: 'sha384' | 'sha256'; maxNonces?: number; timeoutMs?: number; startNonce?: number; stride?: number };

const POW_WORKER_IDLE_MS = 60_000;
const MAX_IDLE_POW_WORKERS = 8;
const POW_WORKER_CHUNK = 32_768;
const POW_MULTICORE_MIN_DIFFICULTY = 14;
type IdlePowWorker = { worker: Worker; timer: ReturnType<typeof setTimeout> };
const idlePowWorkers: IdlePowWorker[] = [];
const seededSha384Workers = new WeakSet<Worker>();
const seededSha256Workers = new WeakSet<Worker>();

async function loadSharedPowWasmModule(algorithm: 'sha384' | 'sha256'): Promise<WebAssembly.Module | undefined> {
  if (typeof WebAssembly === 'undefined') return undefined;
  try {
    if (algorithm === 'sha256') {
      const { getWasmAccelModule } = await import('./wasm-accel.ts');
      return (await getWasmAccelModule()) ?? undefined;
    }
    const { getPqWasmModule } = await import('./pq-crypto.generated.ts');
    return await getPqWasmModule();
  } catch {
    return undefined;
  }
}

function acquirePowWorker(): Worker {
  const pooled = idlePowWorkers.pop();
  if (pooled) {
    clearTimeout(pooled.timer);
    return pooled.worker;
  }
  return new Worker(new URL('./pow.worker.ts', import.meta.url), { type: 'module' });
}

function releasePowWorker(worker: Worker): void {
  if (idlePowWorkers.length >= MAX_IDLE_POW_WORKERS) {
    worker.terminate();
    return;
  }
  const entry: IdlePowWorker = {
    worker,
    timer: setTimeout(() => {
      const idx = idlePowWorkers.indexOf(entry);
      if (idx >= 0) idlePowWorkers.splice(idx, 1);
      worker.terminate();
    }, POW_WORKER_IDLE_MS),
  };
  idlePowWorkers.push(entry);
}

function powWorkerConcurrency(difficulty: number, maxNonces?: number): number {
  if (difficulty < POW_MULTICORE_MIN_DIFFICULTY) return 1;
  const hw = typeof navigator !== 'undefined' && Number.isFinite(navigator.hardwareConcurrency)
    ? navigator.hardwareConcurrency
    : 2;
  const maxByBudget = maxNonces ? Math.max(1, Math.ceil(maxNonces / POW_WORKER_CHUNK)) : 8;
  return Math.min(Math.max(1, hw - 1), MAX_IDLE_POW_WORKERS, maxByBudget);
}

export async function solvePowInWorker(
  task: PowWorkerTask,
  timeoutMs: number,
  signal?: AbortSignal,
): Promise<string> {
  signal?.throwIfAborted();
  const count = powWorkerConcurrency(task.difficulty, task.maxNonces);
  const algorithm = task.algorithm ?? 'sha384';
  const seededSet = algorithm === 'sha256' ? seededSha256Workers : seededSha384Workers;
  // Compile Wasm ONCE and structured-clone the compiled WebAssembly.Module to unseeded workers (eliminates N-way recompile!)
  const sharedModule = count > 1 ? await loadSharedPowWasmModule(algorithm) : undefined;
  signal?.throwIfAborted();
  return new Promise((resolve, reject) => {
    const workers: Worker[] = [];
    const finished = new Uint8Array(count);
    let remaining = count;
    let settled = false;

    const finish = (nonce: string | null, reusableIdx: number, failure?: unknown) => {
      if (settled) return;
      settled = true;
      clearTimeout(timer);
      signal?.removeEventListener('abort', cancel);
      for (let i = 0; i < workers.length; i++) {
        const w = workers[i];
        w.onmessage = null;
        w.onerror = null;
        // Return already-idle workers to pool; immediately terminate still-crunching siblings to free CPU cores!
        if (i === reusableIdx || finished[i] === 1) releasePowWorker(w);
        else w.terminate();
      }
      if (nonce !== null) resolve(nonce);
      else reject(failure ?? new Error('The security challenge could not be solved'));
    };

    const cancel = () => finish(null, -1, signal?.reason);
    const timer = setTimeout(() => finish(null, -1, new Error('The security challenge timed out')), timeoutMs);
    if (signal) {
      signal.addEventListener('abort', cancel, { once: true });
      if (signal.aborted) {
        cancel();
        return;
      }
    }

    const stride = count * POW_WORKER_CHUNK;
    for (let i = 0; i < count; i++) {
      const worker = acquirePowWorker();
      workers.push(worker);
      const idx = i;
      worker.onmessage = (event: MessageEvent<unknown>) => {
        if (settled) return;
        finished[idx] = 1;
        const value = event.data;
        if (typeof value === 'string' && /^[0-9]{1,10}$/.test(value)) {
          finish(value, idx);
          return;
        }
        remaining--;
        if (remaining === 0) finish(null, idx);
      };
      worker.onerror = () => {
        if (settled) return;
        remaining--;
        if (remaining === 0) finish(null, -1);
      };
      try {
        const attachModule = sharedModule !== undefined && !seededSet.has(worker);
        if (attachModule) seededSet.add(worker);
        const msg = count === 1
          ? (attachModule ? { ...task, wasmModule: sharedModule } : task)
          : (attachModule
            ? { ...task, startNonce: idx * POW_WORKER_CHUNK, stride, wasmModule: sharedModule }
            : { ...task, startNonce: idx * POW_WORKER_CHUNK, stride });
        worker.postMessage(msg);
      } catch (error) {
        finish(null, -1, error);
        return;
      }
    }
  });
}

export function solveScopedPow(challenge: PowChallenge, clientNonce: string, signal: AbortSignal): Promise<string> {
  if (!/^[A-Fa-f0-9]{32}$/.test(challenge.salt) || !/^[A-Za-z0-9_-]{64}$/.test(challenge.signature) ||
      !/^[A-Fa-f0-9]{32}$/.test(clientNonce) || challenge.difficulty !== WireLimits.PowChallengeDifficulty)
    throw new ProtocolError('Unsupported security challenge');
  return solvePowInWorker(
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
