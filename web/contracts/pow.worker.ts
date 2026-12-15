import { WireLimits } from './wire-constants.generated.ts';

type Input =
  | { salt: string; clientNonce: string; difficulty: number; algorithm?: 'sha384' | 'sha256'; maxNonces?: number; timeoutMs?: number; startNonce?: number; stride?: number; wasmModule?: WebAssembly.Module }
  | { prefix: string; suffix: string; difficulty: number; algorithm?: 'sha384' | 'sha256'; maxNonces?: number; timeoutMs?: number; startNonce?: number; stride?: number; wasmModule?: WebAssembly.Module };

interface Sha384WasmExports {
  readonly memory: WebAssembly.Memory;
  readonly pq_alloc_offset: () => number;
  readonly sha384_pow_batch: (
    preOff: number, preLen: number, sufOff: number, sufLen: number,
    startNonce: number, count: number, difficulty: number,
  ) => number;
}

interface Sha256WasmExports {
  readonly memory: WebAssembly.Memory;
  readonly sha256_pow_batch: (
    preLen: number, sufLen: number, startNonce: number, count: number, difficulty: number,
  ) => number;
}

const DEFAULT_MAX_NONCES = 131_072;
const WASM_BATCH_SIZE = 32_768;
const SHA256_POW_PREFIX_OFFSET = 0x1200;
const SHA256_POW_SUFFIX_OFFSET = 0x1280;
const encoder = new TextEncoder();

let sha384Runtime: { exports: Sha384WasmExports; baseOffset: number } | undefined;
let sha256Runtime: { exports: Sha256WasmExports } | undefined;

async function ensureSha384Runtime(mod?: WebAssembly.Module) {
  if (sha384Runtime) return sha384Runtime;
  if (!mod) return undefined;
  const inst = await WebAssembly.instantiate(mod);
  const exports = inst.exports as unknown as Sha384WasmExports;
  sha384Runtime = { exports, baseOffset: exports.pq_alloc_offset() >>> 0 };
  return sha384Runtime;
}

async function ensureSha256Runtime(mod?: WebAssembly.Module) {
  if (sha256Runtime) return sha256Runtime;
  if (!mod) return undefined;
  const inst = await WebAssembly.instantiate(mod);
  sha256Runtime = { exports: inst.exports as unknown as Sha256WasmExports };
  return sha256Runtime;
}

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
    const rt = await ensureSha256Runtime(input.wasmModule).catch(() => undefined);
    if (rt && prefix.byteLength <= 109 && suffix.byteLength <= 109 && prefix.byteLength + suffix.byteLength <= 109 &&
        Number.isInteger(input.difficulty) && input.difficulty >= 1 && input.difficulty <= 64) {
      const mem = new Uint8Array(rt.exports.memory.buffer);
      mem.set(prefix, SHA256_POW_PREFIX_OFFSET);
      mem.set(suffix, SHA256_POW_SUFFIX_OFFSET);
      for (let nonce = startNonce; nonce < maxNonces && performance.now() < stop; nonce += stride) {
        const count = Math.min(WASM_BATCH_SIZE, maxNonces - nonce);
        const found = rt.exports.sha256_pow_batch(
          prefix.byteLength, suffix.byteLength, nonce | 0, count | 0, input.difficulty | 0,
        );
        if (found >= 0) return String(found);
      }
      return null;
    }
  } else {
    const rt = await ensureSha384Runtime(input.wasmModule).catch(() => undefined);
    if (rt && prefix.byteLength + suffix.byteLength <= 220 &&
        Number.isInteger(input.difficulty) && input.difficulty >= 1 && input.difficulty <= 64) {
      const preOff = rt.baseOffset;
      const sufOff = preOff + ((Math.max(1, prefix.byteLength) + 15) & ~15);
      const mem = new Uint8Array(rt.exports.memory.buffer);
      if (prefix.byteLength > 0) mem.set(prefix, preOff);
      if (suffix.byteLength > 0) mem.set(suffix, sufOff);
      for (let nonce = startNonce; nonce < maxNonces && performance.now() < stop; nonce += stride) {
        const count = Math.min(WASM_BATCH_SIZE, maxNonces - nonce);
        const found = rt.exports.sha384_pow_batch(
          preOff, prefix.byteLength, sufOff, suffix.byteLength, nonce >>> 0, count >>> 0, input.difficulty >>> 0,
        );
        if (found >= 0) return String(found);
      }
      return null;
    }
  }

  return solveFallback(prefixStr, suffixStr, input.difficulty, algorithm, startNonce, stride, maxNonces, stop);
}

self.onmessage = async (event: MessageEvent<Input>) => {
  try { self.postMessage(await solve(event.data)); }
  catch { self.postMessage(null); }
};
