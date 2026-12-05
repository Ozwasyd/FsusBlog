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
  readonly fspk_score_page: (
    shardPtr: number,
    shardLen: number,
    hashesPtr: number,
    hashCount: number,
    scoresPtr: number,
    outRowsPtr: number,
    phraseSlotsPtr: number,
    phraseWidth: number,
    spansPtr: number,
  ) => number;
  readonly fspk_extract_postings: (
    shardPtr: number,
    shardLen: number,
    hashesPtr: number,
    hashCount: number,
    outTablePtr: number,
    outCandRowsPtr: number,
    seenPtr: number,
  ) => number;
  readonly fspk_accumulate_df: (
    shardPtr: number,
    shardLen: number,
    hashesPtr: number,
    hashCount: number,
    outDfsPtr: number,
    outTotalLenPtr: number,
  ) => number;
}

interface WasmRuntime {
  readonly exports: WasmAccelExports;
  mem: Uint8Array;
  postingsBorrowed: boolean;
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
    cachedRuntime = { exports, mem: new Uint8Array(exports.memory.buffer), postingsBorrowed: false };
    return cachedRuntime;
  } catch {
    cachedRuntime = false;
    return null;
  }
}

function ensureBuffer(rt: WasmRuntime, requiredBytes: number): Uint8Array | null {
  if (rt.postingsBorrowed) return null;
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
  if (prefix.byteLength > 109 || suffix.byteLength > 109 || prefix.byteLength + suffix.byteLength > 109) {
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

const align8 = (n: number): number => (n + 7) & ~7;

export interface WasmFspkScoreResult {
  readonly scores: Float64Array;
  readonly matchedRows: Uint32Array;
  readonly phraseSpans?: Uint32Array;
}

function useFspkScorePageWasm<T>(
  shard: Uint8Array,
  hashes: readonly number[],
  docCount: number,
  consume: (scores: Float64Array, matchedRows: Uint32Array, phraseSpans: Uint32Array | undefined) => T,
  phraseSlots?: readonly number[],
  phraseWidth = 0,
): T | null {
  if (docCount <= 0 || docCount > 65_536 || hashes.length === 0 || hashes.length > 256) return null;
  if (phraseWidth > 0 && (!phraseSlots || phraseSlots.length !== hashes.length)) return null;
  const rt = getRuntime();
  if (!rt) return null;

  const shardPtr = WASM_ACCEL_DATA_OFFSET;
  const hashesPtr = align8(shardPtr + shard.byteLength);
  const scoresPtr = align8(hashesPtr + hashes.length * 4);
  const outRowsPtr = scoresPtr + docCount * 8;
  const phraseSlotsPtr = outRowsPtr + docCount * 4;
  const spansPtr = phraseSlotsPtr + (phraseWidth > 0 ? hashes.length * 4 : 0);
  const spansLen = phraseWidth > 0 ? docCount * phraseWidth * 2 : 0;
  const totalBytes = spansPtr + spansLen * 4 - WASM_ACCEL_DATA_OFFSET;

  const mem = ensureBuffer(rt, totalBytes);
  if (!mem) return null;
  rt.postingsBorrowed = true;
  try {
    mem.set(shard, shardPtr);

    const hashView = new Uint32Array(mem.buffer, hashesPtr, hashes.length);
    for (let i = 0; i < hashes.length; i++) hashView[i] = hashes[i] >>> 0;
    if (phraseWidth > 0 && phraseSlots) {
      const slotView = new Int32Array(mem.buffer, phraseSlotsPtr, hashes.length);
      for (let i = 0; i < hashes.length; i++) slotView[i] = phraseSlots[i] | 0;
    }

    const matched = rt.exports.fspk_score_page(
      shardPtr,
      shard.byteLength,
      hashesPtr,
      hashes.length,
      scoresPtr,
      outRowsPtr,
      phraseSlotsPtr,
      phraseWidth,
      spansPtr,
    );
    if (matched < 0) return null;

    return consume(
      new Float64Array(mem.buffer, scoresPtr, docCount),
      new Uint32Array(mem.buffer, outRowsPtr, matched),
      phraseWidth > 0 ? new Uint32Array(mem.buffer, spansPtr, spansLen) : undefined,
    );
  } finally {
    rt.postingsBorrowed = false;
  }
}

/** @internal Consume the views synchronously. Only independently owned results may leave the callback. */
export function withFspkScorePageWasm<T>(
  shard: Uint8Array,
  hashes: readonly number[],
  docCount: number,
  consume: (scores: Float64Array, matchedRows: Uint32Array, phraseSpans: Uint32Array | undefined) => T,
  phraseSlots?: readonly number[],
  phraseWidth = 0,
): T | null {
  return useFspkScorePageWasm(shard, hashes, docCount, consume, phraseSlots, phraseWidth);
}

export function fspkScorePageWasm(
  shard: Uint8Array,
  hashes: readonly number[],
  docCount: number,
  phraseSlots?: readonly number[],
  phraseWidth = 0,
): WasmFspkScoreResult | null {
  return useFspkScorePageWasm(
    shard,
    hashes,
    docCount,
    (scores, matchedRows, phraseSpans) => ({
      scores: scores.slice(),
      matchedRows: matchedRows.slice(),
      phraseSpans: phraseSpans ? phraseSpans.slice() : undefined,
    }),
    phraseSlots,
    phraseWidth,
  );
}

export interface WasmFspkDfResult {
  readonly docCount: number;
  readonly totalDocLength: number;
  readonly dfs: Uint32Array;
}

export function fspkAccumulateDfWasm(
  shard: Uint8Array,
  hashes: readonly number[],
): WasmFspkDfResult | null {
  if (hashes.length > 256) return null;
  const rt = getRuntime();
  if (!rt) return null;

  const shardPtr = WASM_ACCEL_DATA_OFFSET;
  const hashesPtr = align8(shardPtr + shard.byteLength);
  const outDfsPtr = align8(hashesPtr + hashes.length * 4);
  const outTotalLenPtr = align8(outDfsPtr + hashes.length * 4);
  const totalBytes = outTotalLenPtr + 8 - WASM_ACCEL_DATA_OFFSET;

  const mem = ensureBuffer(rt, totalBytes);
  if (!mem) return null;
  mem.set(shard, shardPtr);

  if (hashes.length > 0) {
    const hashView = new Uint32Array(mem.buffer, hashesPtr, hashes.length);
    for (let i = 0; i < hashes.length; i++) hashView[i] = hashes[i] >>> 0;
  }

  const docCount = rt.exports.fspk_accumulate_df(
    shardPtr,
    shard.byteLength,
    hashesPtr,
    hashes.length,
    outDfsPtr,
    outTotalLenPtr,
  );
  if (docCount < 0) return null;

  const totalDocLength = new Float64Array(mem.buffer, outTotalLenPtr, 1)[0];
  const dfs = hashes.length > 0
    ? new Uint32Array(mem.buffer, outDfsPtr, hashes.length).slice()
    : new Uint32Array(0);
  return { docCount, totalDocLength, dfs };
}

export interface WasmFspkPostingsResult {
  /** Flat table indexed by (hashIndex * docCount + row) * 3: [packedTfPresent, posStart, posEnd]. */
  readonly table: Uint32Array;
  readonly candRows: Uint32Array;
}

function useFspkPostingsWasm<T>(
  shard: Uint8Array,
  hashes: readonly number[],
  docCount: number,
  consume: (table: Uint32Array, candRows: Uint32Array) => T,
): T | null {
  if (docCount <= 0 || docCount > 65_536 || hashes.length === 0 || hashes.length > 256) return null;
  const rt = getRuntime();
  if (!rt) return null;

  const shardPtr = WASM_ACCEL_DATA_OFFSET;
  const hashesPtr = align8(shardPtr + shard.byteLength);
  const tablePtr = align8(hashesPtr + hashes.length * 4);
  const tableWords = hashes.length * docCount * 3;
  const candRowsPtr = tablePtr + tableWords * 4;
  const seenPtr = candRowsPtr + docCount * 4;
  const totalBytes = seenPtr + docCount - WASM_ACCEL_DATA_OFFSET;

  const mem = ensureBuffer(rt, totalBytes);
  if (!mem) return null;
  rt.postingsBorrowed = true;
  try {
    mem.set(shard, shardPtr);
    const hashView = new Uint32Array(mem.buffer, hashesPtr, hashes.length);
    for (let i = 0; i < hashes.length; i++) hashView[i] = hashes[i] >>> 0;

    const candCount = rt.exports.fspk_extract_postings(
      shardPtr,
      shard.byteLength,
      hashesPtr,
      hashes.length,
      tablePtr,
      candRowsPtr,
      seenPtr,
    );
    if (candCount < 0) return null;
    return consume(
      new Uint32Array(mem.buffer, tablePtr, tableWords),
      new Uint32Array(mem.buffer, candRowsPtr, candCount),
    );
  } finally {
    rt.postingsBorrowed = false;
  }
}

/** @internal Consume the views synchronously. Only independently owned results may leave the callback. */
export function withFspkPostingsWasm<T extends readonly unknown[]>(
  shard: Uint8Array,
  hashes: readonly number[],
  docCount: number,
  consume: (table: Uint32Array, candRows: Uint32Array) => T,
): T | null {
  return useFspkPostingsWasm(shard, hashes, docCount, consume);
}

export function fspkExtractPostingsWasm(
  shard: Uint8Array,
  hashes: readonly number[],
  docCount: number,
): WasmFspkPostingsResult | null {
  return useFspkPostingsWasm(shard, hashes, docCount, (table, candRows) => ({
    table: table.slice(),
    candRows: candRows.slice(),
  }));
}
