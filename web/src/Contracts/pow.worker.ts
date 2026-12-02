import { solvePowBatchWasm } from './wasm-accel.ts';
import { WireLimits } from './wire.generated.ts';

type Input = { salt: string; clientNonce: string; difficulty: number };

const MAX_NONCES = 131_072;
const WASM_BATCH_SIZE = 16_384;

async function solveFallback(
  salt: string,
  clientNonce: string,
  difficulty: number,
  startNonce: number,
  stop: number,
): Promise<string | null> {
  const encoder = new TextEncoder();
  const wholeBytes = Math.floor(difficulty / 8);
  const remaining = difficulty % 8;
  for (let nonce = startNonce; nonce < MAX_NONCES && performance.now() < stop; nonce++) {
    const input = encoder.encode(`${salt}:${nonce}:${clientNonce}`);
    const hash = new Uint8Array(await crypto.subtle.digest('SHA-256', input));
    if (hash.subarray(0, wholeBytes).every(byte => byte === 0) &&
        (remaining === 0 || hash[wholeBytes] >>> (8 - remaining) === 0)) return String(nonce);
  }
  return null;
}

async function solve({ salt, clientNonce, difficulty }: Input): Promise<string | null> {
  const stop = performance.now() + WireLimits.PowWorkerMilliseconds;
  const encoder = new TextEncoder();
  const prefix = encoder.encode(`${salt}:`);
  const suffix = encoder.encode(`:${clientNonce}`);

  // Fast batched WebAssembly SHA-256 PoW solver (~30x-100x faster than per-nonce WebCrypto Promises)
  for (let nonce = 0; nonce < MAX_NONCES && performance.now() < stop; nonce += WASM_BATCH_SIZE) {
    const count = Math.min(WASM_BATCH_SIZE, MAX_NONCES - nonce);
    const found = solvePowBatchWasm(prefix, suffix, nonce, count, difficulty);
    if (found === null) {
      return solveFallback(salt, clientNonce, difficulty, nonce, stop);
    }
    if (found >= 0) return String(found);
  }
  return null;
}

self.onmessage = async (event: MessageEvent<Input>) => {
  try { self.postMessage(await solve(event.data)); }
  catch { self.postMessage(null); }
};
