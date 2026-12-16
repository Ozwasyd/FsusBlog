// GENERATED FILE — DO NOT HAND-EDIT.
// Source: wasm/pq_wasm.cpp
// Binary: web/contracts/pq-crypto.wasm
// Producer: python3 tools/build_wasm.py

export const PQ_WASM_SOURCE_SHA384 = '59f27152e0bb0bca5f8c4b213fa22f9677900754ab15cc9123a39f8154f6ea6584ab199c389689146a8035f7b87873cf';
export const PQ_WASM_BINARY_SHA384 = 'bb315903f90dd20d73190580e10db7ea32c5b8b17cbe0bb0dce1e3a880777ef5eccc29ee19261fa2c6efaaceda4f675b';
export const PQ_WASM_BYTE_LENGTH = 96712;

export const ML_DSA_65_SEED_BYTES = 32;
export const ML_DSA_65_PK_BYTES = 1952;
export const ML_DSA_65_SK_BYTES = 4032;
export const ML_DSA_65_SIG_BYTES = 3309;
export const SHA_384_BYTES = 48;

interface PqWasmExports {
  readonly memory: WebAssembly.Memory;
  readonly pq_alloc_offset: () => number;
  readonly mldsa65_keygen_from_seed: (seedPtr: number, pkPtr: number, skPtr: number) => number;
  readonly mldsa65_wipe_sign_cache: () => void;
  readonly mldsa65_sign_from_seed: (
    seedPtr: number,
    msgPtr: number,
    msgLen: number,
    ctxPtr: number,
    ctxLen: number,
    rndPtr: number,
    sigPtr: number,
  ) => number;
  readonly mldsa65_sign_from_sk: (
    skPtr: number,
    msgPtr: number,
    msgLen: number,
    ctxPtr: number,
    ctxLen: number,
    rndPtr: number,
    sigPtr: number,
    externalDomainSep: number,
  ) => number;
  readonly mldsa65_verify: (
    pkPtr: number,
    msgPtr: number,
    msgLen: number,
    ctxPtr: number,
    ctxLen: number,
    sigPtr: number,
    externalDomainSep: number,
  ) => number;
  readonly sha384_once: (dataPtr: number, len: number, outPtr: number) => void;
  readonly sha384_pow_batch: (
    prefixPtr: number,
    prefixLen: number,
    suffixPtr: number,
    suffixLen: number,
    startNonce: number,
    count: number,
    difficulty: number,
  ) => number;
}

interface PqWasmRuntime {
  readonly exports: PqWasmExports;
  readonly baseOffset: number;
  mem: Uint8Array<ArrayBuffer>;
}

let modulePromise: Promise<WebAssembly.Module> | null = null;
let runtimePromise: Promise<PqWasmRuntime> | null = null;
let cachedRuntime: PqWasmRuntime | null = null;

async function loadPqWasmModule(): Promise<WebAssembly.Module> {
  if (typeof __dirname === 'string') {
    const fsSpec = 'node:fs/promises';
    const pathSpec = 'node:path';
    const fsMod = (await import(/* @vite-ignore */ fsSpec)) as {
      readFile: (path: string | URL) => Promise<Uint8Array<ArrayBuffer>>;
    };
    const pathMod = (await import(/* @vite-ignore */ pathSpec)) as {
      join: (...parts: string[]) => string;
    };
    return WebAssembly.compile(await fsMod.readFile(pathMod.join(__dirname, 'pq-crypto.wasm')));
  }
  const { PQ_WASM_URL: url } = await import('./pq-crypto.wasm-url.mjs');
  if (url.protocol === 'file:') {
    const fsSpec = 'node:fs/promises';
    const fsMod = (await import(/* @vite-ignore */ fsSpec)) as {
      readFile: (path: URL) => Promise<Uint8Array<ArrayBuffer>>;
    };
    return WebAssembly.compile(await fsMod.readFile(url));
  }
  if (typeof WebAssembly.compileStreaming === 'function') {
    try {
      return await WebAssembly.compileStreaming(fetch(url));
    } catch {
      // Fallback when server omits application/wasm or under custom fetch mocks.
    }
  }
  const res = await fetch(url);
  if (!res.ok) throw new Error(`Failed to fetch PQC Wasm binary (${res.status})`);
  return WebAssembly.compile(await res.arrayBuffer());
}

function syncMem(rt: PqWasmRuntime): Uint8Array<ArrayBuffer> {
  const buf = rt.exports.memory.buffer as ArrayBuffer;
  if (rt.mem.buffer !== buf) rt.mem = new Uint8Array(buf);
  return rt.mem;
}

function ensureCapacity(rt: PqWasmRuntime, neededBytes: number): Uint8Array<ArrayBuffer> {
  let mem = syncMem(rt);
  const requiredEnd = rt.baseOffset + neededBytes;
  if (requiredEnd > mem.byteLength) {
    const extraPages = Math.ceil((requiredEnd - mem.byteLength) / 65_536);
    rt.exports.memory.grow(extraPages);
    mem = syncMem(rt);
  }
  return mem;
}

export function getPqWasmModule(): Promise<WebAssembly.Module> {
  if (!modulePromise) {
    modulePromise = loadPqWasmModule();
  }
  return modulePromise;
}

export function initPqWasmFromModule(mod: WebAssembly.Module): Promise<void> {
  if (!modulePromise) modulePromise = Promise.resolve(mod);
  if (!runtimePromise) {
    runtimePromise = (async () => {
      const instance = await WebAssembly.instantiate(mod, {});
      const exports = instance.exports as unknown as PqWasmExports;
      const baseOffset = exports.pq_alloc_offset() >>> 0;
      const rt: PqWasmRuntime = {
        exports,
        baseOffset,
        mem: new Uint8Array(exports.memory.buffer as ArrayBuffer),
      };
      cachedRuntime = rt;
      return rt;
    })();
  }
  return runtimePromise.then(() => undefined);
}

async function getPqWasmRuntime(): Promise<PqWasmRuntime> {
  if (cachedRuntime) return cachedRuntime;
  if (!runtimePromise) {
    runtimePromise = (async () => {
      const mod = await getPqWasmModule();
      const instance = await WebAssembly.instantiate(mod, {});
      const exports = instance.exports as unknown as PqWasmExports;
      const baseOffset = exports.pq_alloc_offset() >>> 0;
      const rt: PqWasmRuntime = {
        exports,
        baseOffset,
        mem: new Uint8Array(exports.memory.buffer as ArrayBuffer),
      };
      cachedRuntime = rt;
      return rt;
    })();
  }
  return runtimePromise;
}

const align16 = (n: number): number => (n + 15) & ~15;

export async function mlDsa65KeygenFromSeed(
  seed: Uint8Array,
): Promise<{ publicKey: Uint8Array<ArrayBuffer>; secretKey: Uint8Array<ArrayBuffer> }> {
  if (seed.byteLength !== ML_DSA_65_SEED_BYTES) {
    throw new Error('ML-DSA-65 seed must be exactly 32 bytes');
  }
  const rt = cachedRuntime ?? await getPqWasmRuntime();
  const seedOff = rt.baseOffset;
  const pkOff = seedOff + align16(ML_DSA_65_SEED_BYTES);
  const skOff = pkOff + align16(ML_DSA_65_PK_BYTES);
  const total = (skOff + align16(ML_DSA_65_SK_BYTES)) - rt.baseOffset;
  const mem = ensureCapacity(rt, total);
  mem.set(seed, seedOff);
  try {
    const ok = rt.exports.mldsa65_keygen_from_seed(seedOff, pkOff, skOff);
    if (ok !== 1) throw new Error('ML-DSA-65 keygen failed');
    const view = syncMem(rt);
    const publicKey = new Uint8Array(new ArrayBuffer(ML_DSA_65_PK_BYTES));
    publicKey.set(view.subarray(pkOff, pkOff + ML_DSA_65_PK_BYTES));
    const secretKey = new Uint8Array(new ArrayBuffer(ML_DSA_65_SK_BYTES));
    secretKey.set(view.subarray(skOff, skOff + ML_DSA_65_SK_BYTES));
    return { publicKey, secretKey };
  } finally {
    const view = syncMem(rt);
    view.fill(0, seedOff, seedOff + ML_DSA_65_SEED_BYTES);
    view.fill(0, skOff, skOff + ML_DSA_65_SK_BYTES);
  }
}

export async function mlDsa65GenerateKeypair(): Promise<{
  seed: Uint8Array<ArrayBuffer>;
  publicKey: Uint8Array<ArrayBuffer>;
}> {
  const seed = new Uint8Array(new ArrayBuffer(ML_DSA_65_SEED_BYTES));
  crypto.getRandomValues(seed);
  const { publicKey, secretKey } = await mlDsa65KeygenFromSeed(seed);
  secretKey.fill(0);
  return { seed, publicKey };
}

export async function wipeMlDsa65SignCache(): Promise<void> {
  if (cachedRuntime) {
    cachedRuntime.exports.mldsa65_wipe_sign_cache();
    return;
  }
  if (!runtimePromise) return;
  const rt = await runtimePromise;
  rt.exports.mldsa65_wipe_sign_cache();
}

export async function mlDsa65SignFromSeed(
  seed: Uint8Array,
  message: Uint8Array,
  context: Uint8Array = new Uint8Array(0),
  rnd?: Uint8Array,
): Promise<Uint8Array<ArrayBuffer>> {
  if (seed.byteLength !== ML_DSA_65_SEED_BYTES) {
    throw new Error('ML-DSA-65 seed must be exactly 32 bytes');
  }
  if (context.byteLength > 255) {
    throw new Error('ML-DSA-65 context exceeds 255 bytes');
  }
  const hedge = rnd ?? crypto.getRandomValues(new Uint8Array(32));
  if (hedge.byteLength !== 32) throw new Error('ML-DSA-65 randomness must be 32 bytes');

  const rt = cachedRuntime ?? await getPqWasmRuntime();
  const seedOff = rt.baseOffset;
  const rndOff = seedOff + align16(ML_DSA_65_SEED_BYTES);
  const ctxOff = rndOff + align16(32);
  const msgOff = ctxOff + align16(Math.max(1, context.byteLength));
  const sigOff = msgOff + align16(Math.max(1, message.byteLength));
  const total = (sigOff + align16(ML_DSA_65_SIG_BYTES)) - rt.baseOffset;
  const mem = ensureCapacity(rt, total);
  mem.set(seed, seedOff);
  mem.set(hedge, rndOff);
  if (context.byteLength > 0) mem.set(context, ctxOff);
  if (message.byteLength > 0) mem.set(message, msgOff);
  try {
    const ok = rt.exports.mldsa65_sign_from_seed(
      seedOff,
      msgOff,
      message.byteLength,
      ctxOff,
      context.byteLength,
      rndOff,
      sigOff,
    );
    if (ok !== 1) throw new Error('ML-DSA-65 signing failed');
    const view = syncMem(rt);
    const sig = new Uint8Array(new ArrayBuffer(ML_DSA_65_SIG_BYTES));
    sig.set(view.subarray(sigOff, sigOff + ML_DSA_65_SIG_BYTES));
    return sig;
  } finally {
    const view = syncMem(rt);
    view.fill(0, seedOff, seedOff + ML_DSA_65_SEED_BYTES);
    view.fill(0, rndOff, rndOff + 32);
  }
}

export async function mlDsa65SignFromSk(
  secretKey: Uint8Array,
  message: Uint8Array,
  context: Uint8Array = new Uint8Array(0),
  rnd?: Uint8Array,
  externalDomainSep = true,
): Promise<Uint8Array<ArrayBuffer>> {
  if (secretKey.byteLength !== ML_DSA_65_SK_BYTES) {
    throw new Error('ML-DSA-65 secret key must be 4032 bytes');
  }
  if (context.byteLength > 255) throw new Error('ML-DSA-65 context exceeds 255 bytes');
  const hedge = rnd ?? crypto.getRandomValues(new Uint8Array(32));
  if (hedge.byteLength !== 32) throw new Error('ML-DSA-65 randomness must be 32 bytes');

  const rt = cachedRuntime ?? await getPqWasmRuntime();
  const skOff = rt.baseOffset;
  const rndOff = skOff + align16(ML_DSA_65_SK_BYTES);
  const ctxOff = rndOff + align16(32);
  const msgOff = ctxOff + align16(Math.max(1, context.byteLength));
  const sigOff = msgOff + align16(Math.max(1, message.byteLength));
  const total = (sigOff + align16(ML_DSA_65_SIG_BYTES)) - rt.baseOffset;
  const mem = ensureCapacity(rt, total);
  mem.set(secretKey, skOff);
  mem.set(hedge, rndOff);
  if (context.byteLength > 0) mem.set(context, ctxOff);
  if (message.byteLength > 0) mem.set(message, msgOff);
  try {
    const ok = rt.exports.mldsa65_sign_from_sk(
      skOff,
      msgOff,
      message.byteLength,
      ctxOff,
      context.byteLength,
      rndOff,
      sigOff,
      externalDomainSep ? 1 : 0,
    );
    if (ok !== 1) throw new Error('ML-DSA-65 signing failed');
    const view = syncMem(rt);
    const sig = new Uint8Array(new ArrayBuffer(ML_DSA_65_SIG_BYTES));
    sig.set(view.subarray(sigOff, sigOff + ML_DSA_65_SIG_BYTES));
    return sig;
  } finally {
    const view = syncMem(rt);
    view.fill(0, skOff, skOff + ML_DSA_65_SK_BYTES);
    view.fill(0, rndOff, rndOff + 32);
  }
}

export async function mlDsa65Verify(
  publicKey: Uint8Array,
  message: Uint8Array,
  signature: Uint8Array,
  context: Uint8Array = new Uint8Array(0),
  externalDomainSep = true,
): Promise<boolean> {
  if (
    publicKey.byteLength !== ML_DSA_65_PK_BYTES ||
    signature.byteLength !== ML_DSA_65_SIG_BYTES ||
    context.byteLength > 255
  ) {
    return false;
  }
  const rt = cachedRuntime ?? await getPqWasmRuntime();
  const pkOff = rt.baseOffset;
  const sigOff = pkOff + align16(ML_DSA_65_PK_BYTES);
  const ctxOff = sigOff + align16(ML_DSA_65_SIG_BYTES);
  const msgOff = ctxOff + align16(Math.max(1, context.byteLength));
  const total = (msgOff + align16(Math.max(1, message.byteLength))) - rt.baseOffset;
  const mem = ensureCapacity(rt, total);
  mem.set(publicKey, pkOff);
  mem.set(signature, sigOff);
  if (context.byteLength > 0) mem.set(context, ctxOff);
  if (message.byteLength > 0) mem.set(message, msgOff);
  return rt.exports.mldsa65_verify(
    pkOff,
    msgOff,
    message.byteLength,
    ctxOff,
    context.byteLength,
    sigOff,
    externalDomainSep ? 1 : 0,
  ) === 1;
}

export async function sha384OnceWasm(bytes: Uint8Array): Promise<Uint8Array<ArrayBuffer>> {
  const rt = cachedRuntime ?? await getPqWasmRuntime();
  const inOff = rt.baseOffset;
  const outOff = inOff + align16(Math.max(1, bytes.byteLength));
  const total = (outOff + align16(SHA_384_BYTES)) - rt.baseOffset;
  const mem = ensureCapacity(rt, total);
  if (bytes.byteLength > 0) mem.set(bytes, inOff);
  rt.exports.sha384_once(inOff, bytes.byteLength, outOff);
  const view = syncMem(rt);
  const out = new Uint8Array(new ArrayBuffer(SHA_384_BYTES));
  out.set(view.subarray(outOff, outOff + SHA_384_BYTES));
  return out;
}

export async function solvePowSha384BatchWasm(
  prefix: Uint8Array,
  suffix: Uint8Array,
  startNonce: number,
  count: number,
  difficulty: number,
): Promise<number | null> {
  if (
    prefix.byteLength + suffix.byteLength > 220 ||
    !Number.isInteger(difficulty) || difficulty < 1 || difficulty > 64 ||
    !Number.isInteger(count) || count <= 0 ||
    !Number.isInteger(startNonce) || startNonce < 0 ||
    startNonce > 0x7fff_ffff || count > 0x7fff_ffff - startNonce
  ) {
    return null;
  }
  const rt = cachedRuntime ?? await getPqWasmRuntime();
  const preOff = rt.baseOffset;
  const sufOff = preOff + align16(Math.max(1, prefix.byteLength));
  const total = (sufOff + align16(Math.max(1, suffix.byteLength))) - rt.baseOffset;
  const mem = ensureCapacity(rt, total);
  if (prefix.byteLength > 0) mem.set(prefix, preOff);
  if (suffix.byteLength > 0) mem.set(suffix, sufOff);
  return rt.exports.sha384_pow_batch(
    preOff,
    prefix.byteLength,
    sufOff,
    suffix.byteLength,
    startNonce >>> 0,
    count >>> 0,
    difficulty >>> 0,
  );
}

// RFC 9881 ML-DSA-65 SPKI prefix (OID 2.16.840.1.101.3.4.3.18) -> extracts 1952-byte raw public key
const ML_DSA_65_SPKI_PREFIX = new Uint8Array([
  0x30, 0x82, 0x07, 0xb2,
  0x30, 0x0b, 0x06, 0x09, 0x60, 0x86, 0x48, 0x01, 0x65, 0x03, 0x04, 0x03, 0x12,
  0x03, 0x82, 0x07, 0xa1, 0x00,
]);

export function parseMlDsa65Spki(keyBytes: Uint8Array): Uint8Array<ArrayBuffer> | null {
  if (keyBytes.byteLength === ML_DSA_65_PK_BYTES) {
    const raw = new Uint8Array(new ArrayBuffer(ML_DSA_65_PK_BYTES));
    raw.set(keyBytes);
    return raw;
  }
  if (keyBytes.byteLength !== ML_DSA_65_SPKI_PREFIX.byteLength + ML_DSA_65_PK_BYTES) {
    return null;
  }
  for (let i = 0; i < ML_DSA_65_SPKI_PREFIX.byteLength; i++) {
    if (keyBytes[i] !== ML_DSA_65_SPKI_PREFIX[i]) return null;
  }
  const raw = new Uint8Array(new ArrayBuffer(ML_DSA_65_PK_BYTES));
  raw.set(keyBytes.subarray(ML_DSA_65_SPKI_PREFIX.byteLength));
  return raw;
}
