import { initPqWasmFromModule, solvePowSha384BatchWasm } from './pq-crypto.generated.ts';
import { initWasmAccel, initWasmAccelFromModule, solvePowBatchWasm } from './wasm-accel.ts';
import { WireLimits } from './wire.generated.ts';

type Input =
  | { salt: string; clientNonce: string; difficulty: number; algorithm?: 'sha384' | 'sha256'; maxNonces?: number; timeoutMs?: number; startNonce?: number; stride?: number; wasmModule?: WebAssembly.Module }
  | { prefix: string; suffix: string; difficulty: number; algorithm?: 'sha384' | 'sha256'; maxNonces?: number; timeoutMs?: number; startNonce?: number; stride?: number; wasmModule?: WebAssembly.Module };

const DEFAULT_MAX_NONCES = 131_072;
const WASM_BATCH_SIZE = 32_768;
const encoder = new TextEncoder();

async function solveFallback(
  prefixStr: string,
  suffixStr: string,
  difficulty: number,
  algorithm: 'sha384' | 'sha256',
  startNonce: number,
  stride: number,
  maxNonces: number,
  stop: number,
): Promise<string | null> {
  const wholeBytes = Math.floor(difficulty / 8);
  const remaining = difficulty % 8;
  const subtleAlg = algorithm === 'sha256' ? 'SHA-256' : 'SHA-384';
  for (let base = startNonce; base < maxNonces && performance.now() < stop; base += stride) {
    const end = Math.min(base + WASM_BATCH_SIZE, maxNonces);
    for (let nonce = base; nonce < end && performance.now() < stop; nonce++) {
      const input = encoder.encode(`${prefixStr}${nonce}${suffixStr}`);
      const hash = new Uint8Array(await crypto.subtle.digest(subtleAlg, input));
      if (hash.subarray(0, wholeBytes).every(byte => byte === 0) &&
          (remaining === 0 || hash[wholeBytes] >>> (8 - remaining) === 0)) return String(nonce);
    }
  }
  return null;
}

async function solve(input: Input): Promise<string | null> {
  const prefixStr = 'prefix' in input ? input.prefix : `${input.salt}:`;
  const suffixStr = 'prefix' in input ? input.suffix : `:${input.clientNonce}`;
  const algorithm = input.algorithm ?? 'sha384';
  const maxNonces = input.maxNonces ?? DEFAULT_MAX_NONCES;
  const timeoutMs = input.timeoutMs ?? WireLimits.PowWorkerMilliseconds;
  const startNonce = Math.max(0, input.startNonce ?? 0);
  const stride = Math.max(WASM_BATCH_SIZE, input.stride ?? WASM_BATCH_SIZE);
  const stop = performance.now() + timeoutMs;
  const prefix = encoder.encode(prefixStr);
  const suffix = encoder.encode(suffixStr);

  if (algorithm === 'sha256') {
    if (input.wasmModule) await initWasmAccelFromModule(input.wasmModule);
    else await initWasmAccel();
  } else if (input.wasmModule) {
    await initPqWasmFromModule(input.wasmModule);
  }

  // Fast batched WebAssembly SIMD128 SHA-384 / SHA-256 PoW solver with multi-core striding support
  for (let nonce = startNonce; nonce < maxNonces && performance.now() < stop; nonce += stride) {
    const count = Math.min(WASM_BATCH_SIZE, maxNonces - nonce);
    const found = algorithm === 'sha256'
      ? solvePowBatchWasm(prefix, suffix, nonce, count, input.difficulty)
      : await solvePowSha384BatchWasm(prefix, suffix, nonce, count, input.difficulty);
    if (found === null) {
      return solveFallback(prefixStr, suffixStr, input.difficulty, algorithm, nonce, stride, maxNonces, stop);
    }
    if (found >= 0) return String(found);
  }
  return null;
}

self.onmessage = async (event: MessageEvent<Input>) => {
  try { self.postMessage(await solve(event.data)); }
  catch { self.postMessage(null); }
};
