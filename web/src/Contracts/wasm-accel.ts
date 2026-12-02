import {
  WASM_ACCEL_BASE64,
  WASM_ACCEL_DATA_OFFSET,
  WASM_ACCEL_POW_PREFIX_OFFSET,
  WASM_ACCEL_POW_SUFFIX_OFFSET,
} from './wasm-accel.generated.ts';

interface WasmAccelExports {
  readonly memory: WebAssembly.Memory;
  readonly crc16_modbus: (ptr: number, len: number) => number;
  readonly fnv1a_64: (ptr: number, len: number) => bigint;
  readonly murmur3_32: (ptr: number, len: number) => number;
  readonly sha256_once: (ptr: number, len: number, outPtr: number) => void;
  readonly sha256_pow_batch: (
    prefixLen: number,
    suffixLen: number,
    startNonce: number,
    count: number,
    difficulty: number,
  ) => number;
}

interface WasmRuntime {
  readonly exports: WasmAccelExports;
  mem: Uint8Array;
}

let cachedRuntime: WasmRuntime | false | undefined;

function decodeBase64Bytes(b64: string): Uint8Array<ArrayBuffer> {
  const binary = atob(b64);
  const out = new Uint8Array(binary.length);
  for (let i = 0; i < binary.length; i++) out[i] = binary.charCodeAt(i);
  return out;
}

function getRuntime(): WasmRuntime | null {
  if (cachedRuntime === false) return null;
  if (cachedRuntime !== undefined) return cachedRuntime;
  if (typeof WebAssembly === 'undefined') {
    cachedRuntime = false;
    return null;
  }
  try {
    const bytes = decodeBase64Bytes(WASM_ACCEL_BASE64);
    const mod = new WebAssembly.Module(bytes);
    const inst = new WebAssembly.Instance(mod);
    const exports = inst.exports as unknown as WasmAccelExports;
    cachedRuntime = { exports, mem: new Uint8Array(exports.memory.buffer) };
    return cachedRuntime;
  } catch {
    cachedRuntime = false;
    return null;
  }
}

function ensureBuffer(rt: WasmRuntime, requiredBytes: number): Uint8Array | null {
  const neededEnd = WASM_ACCEL_DATA_OFFSET + requiredBytes;
  if (rt.mem.buffer !== rt.exports.memory.buffer) {
    rt.mem = new Uint8Array(rt.exports.memory.buffer);
  }
  if (neededEnd > rt.mem.byteLength) {
    const extraPages = Math.ceil((neededEnd - rt.mem.byteLength) / 65_536);
    try {
      rt.exports.memory.grow(extraPages);
      rt.mem = new Uint8Array(rt.exports.memory.buffer);
    } catch {
      return null;
    }
  }
  return rt.mem;
}

export function isWasmAccelReady(): boolean {
  return getRuntime() !== null;
}

export function crc16Wasm(payload: Uint8Array): number | null {
  const rt = getRuntime();
  if (!rt) return null;
  const mem = ensureBuffer(rt, payload.byteLength);
  if (!mem) return null;
  mem.set(payload, WASM_ACCEL_DATA_OFFSET);
  return rt.exports.crc16_modbus(WASM_ACCEL_DATA_OFFSET, payload.byteLength) & 0xffff;
}

export function fnv1a64Wasm(bytes: Uint8Array): bigint | null {
  const rt = getRuntime();
  if (!rt) return null;
  const mem = ensureBuffer(rt, bytes.byteLength);
  if (!mem) return null;
  mem.set(bytes, WASM_ACCEL_DATA_OFFSET);
  return BigInt.asUintN(64, rt.exports.fnv1a_64(WASM_ACCEL_DATA_OFFSET, bytes.byteLength));
}

export function murmur32Wasm(bytes: Uint8Array): number | null {
  const rt = getRuntime();
  if (!rt) return null;
  const mem = ensureBuffer(rt, bytes.byteLength);
  if (!mem) return null;
  mem.set(bytes, WASM_ACCEL_DATA_OFFSET);
  return rt.exports.murmur3_32(WASM_ACCEL_DATA_OFFSET, bytes.byteLength) >>> 0;
}

export function sha256OnceWasm(bytes: Uint8Array): Uint8Array | null {
  const rt = getRuntime();
  if (!rt) return null;
  const outOffset = WASM_ACCEL_DATA_OFFSET + bytes.byteLength;
  const mem = ensureBuffer(rt, bytes.byteLength + 32);
  if (!mem) return null;
  mem.set(bytes, WASM_ACCEL_DATA_OFFSET);
  rt.exports.sha256_once(WASM_ACCEL_DATA_OFFSET, bytes.byteLength, outOffset);
  return mem.slice(outOffset, outOffset + 32);
}

export function solvePowBatchWasm(
  prefix: Uint8Array,
  suffix: Uint8Array,
  startNonce: number,
  count: number,
  difficulty: number,
): number | null {
  if (prefix.byteLength > 64 || suffix.byteLength > 64 || prefix.byteLength + suffix.byteLength > 109) {
    return null;
  }
  if (difficulty < 1 || difficulty > 64 || count <= 0 || startNonce < 0) return null;
  const rt = getRuntime();
  if (!rt) return null;
  if (rt.mem.buffer !== rt.exports.memory.buffer) {
    rt.mem = new Uint8Array(rt.exports.memory.buffer);
  }
  rt.mem.set(prefix, WASM_ACCEL_POW_PREFIX_OFFSET);
  rt.mem.set(suffix, WASM_ACCEL_POW_SUFFIX_OFFSET);
  return rt.exports.sha256_pow_batch(
    prefix.byteLength,
    suffix.byteLength,
    startNonce | 0,
    count | 0,
    difficulty | 0,
  );
}
