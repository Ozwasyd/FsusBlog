import { decodeBase64Bytes } from './wasm-bytes.ts';
import {
  WASM_ACCEL_BASE64,
  WASM_ACCEL_DATA_OFFSET,
  WASM_ACCEL_PREFIX_OFFSET,
  WASM_ACCEL_POW_PREFIX_OFFSET,
  WASM_ACCEL_POW_SUFFIX_OFFSET,
  WASM_ACCEL_SMALL_SCRATCH_CAP,
  WASM_ACCEL_SMALL_SCRATCH_OFFSET,
} from './wasm-accel.generated.ts';

interface WasmAccelExports {
  readonly memory: WebAssembly.Memory;
  readonly crc16_modbus: (ptr: number, len: number) => number;
  readonly fnv1a_64: (ptr: number, len: number) => bigint;
  readonly murmur3_32: (ptr: number, len: number) => number;
  readonly fspk_mixed_prefix?: WasmAccelExports['fspk_ascii_prefix'];
  readonly fspk_mixed_prefix_table?: WasmAccelExports['fspk_ascii_prefix_table'];
  readonly fspk_ascii_prefix_table?: (
    padded: number, length: number, first: number, pairs: number, size: number, out: number,
  ) => number;
  readonly fspk_ascii_prefix?: (padded: number, len: number, first: number, second: number) => number;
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
  readonly fspk_validate_postings?: (
    shardPtr: number,
    shardLen: number,
    maxWord: number,
    tfLen: number,
    rowsPtr: number,
  ) => number;
  readonly fspk_validate_shard?: (
    shardPtr: number,
    shardLen: number,
    maxWord: number,
    tfLen: number,
    taxLimit: number,
    titleLimit: number,
    maxTags: number,
    scratchPtr: number,
  ) => number;
  readonly fspk_short_prefix_shard?: (
    metaPtr: number,
    metaLen: number,
    docCount: number,
    catCount: number,
    tagCount: number,
    catRel: number,
    tagRel: number,
    tagRefRel: number,
    strRel: number,
    prefixCount: number,
    singleCode: number,
    packMode: number,
    scratchPtr: number,
    outWeightsPtr: number,
    outFbPtr: number,
  ) => number;
}

interface WasmRuntime {
  readonly exports: WasmAccelExports;
  mem: Uint8Array;
  u16: Uint16Array;
  u32: Uint32Array;
  i32: Int32Array;
  f64: Float64Array;
  postingsBorrowed: boolean;
  stagedShardBuf: ArrayBufferLike | null;
  stagedShardOffset: number;
  stagedShardLength: number;
  stagedPrefixes?: { codes: Uint16Array; counts: DataView };
}

function syncViews(rt: WasmRuntime): void {
  const buf = rt.exports.memory.buffer;
  if (rt.mem.buffer !== buf) {
    rt.mem = new Uint8Array(buf);
    rt.u16 = new Uint16Array(buf);
    rt.u32 = new Uint32Array(buf);
    rt.i32 = new Int32Array(buf);
    rt.f64 = new Float64Array(buf);
    rt.stagedShardBuf = null;
    rt.stagedPrefixes = undefined;
  }
}

function stageFspkShard(rt: WasmRuntime, mem: Uint8Array, shard: Uint8Array): void {
  if (
    rt.stagedShardBuf === shard.buffer &&
    rt.stagedShardOffset === shard.byteOffset &&
    rt.stagedShardLength === shard.byteLength
  ) {
    return;
  }
  mem.set(shard, WASM_ACCEL_DATA_OFFSET);
  rt.stagedShardBuf = shard.buffer;
  rt.stagedShardOffset = shard.byteOffset;
  rt.stagedShardLength = shard.byteLength;
}

let cachedRuntime: WasmRuntime | false | undefined;
let modulePromise: Promise<WebAssembly.Module | null> | null = null;
let initPromise: Promise<WasmRuntime | null> | null = null;
let syncAttempted = false;

function buildRuntime(inst: WebAssembly.Instance): WasmRuntime {
  const exports = inst.exports as unknown as WasmAccelExports;
  const buf = exports.memory.buffer;
  return {
    exports,
    mem: new Uint8Array(buf),
    u16: new Uint16Array(buf),
    u32: new Uint32Array(buf),
    i32: new Int32Array(buf),
    f64: new Float64Array(buf),
    postingsBorrowed: false,
    stagedShardBuf: null,
    stagedShardOffset: 0,
    stagedShardLength: 0,
  };
}

export function getWasmAccelModule(): Promise<WebAssembly.Module | null> {
  if (typeof WebAssembly === 'undefined') return Promise.resolve(null);
  if (!modulePromise) {
    modulePromise = WebAssembly.compile(decodeBase64Bytes(WASM_ACCEL_BASE64)).catch(() => null);
  }
  return modulePromise;
}

export function initWasmAccelFromModule(mod: WebAssembly.Module): Promise<boolean> {
  if (cachedRuntime && typeof cachedRuntime === 'object') return Promise.resolve(true);
  if (typeof WebAssembly === 'undefined') {
    cachedRuntime = false;
    return Promise.resolve(false);
  }
  if (!modulePromise) modulePromise = Promise.resolve(mod);
  if (!initPromise) {
    initPromise = (async () => {
      try {
        const instance = await WebAssembly.instantiate(mod);
        cachedRuntime = buildRuntime(instance);
        return cachedRuntime;
      } catch {
        cachedRuntime = false;
        return null;
      }
    })();
  }
  return initPromise.then(rt => rt !== null);
}

/**
 * Non-blocking async Wasm instantiation for Chromium main threads where synchronous
 * WebAssembly.Module compilation of >4 KiB modules throws RangeError.
 */
export function initWasmAccel(): Promise<boolean> {
  if (cachedRuntime && typeof cachedRuntime === 'object') return Promise.resolve(true);
  if (cachedRuntime === false || typeof WebAssembly === 'undefined') {
    cachedRuntime = false;
    return Promise.resolve(false);
  }
  if (!initPromise) {
    initPromise = (async () => {
      try {
        const mod = await getWasmAccelModule();
        if (!mod) {
          cachedRuntime = false;
          return null;
        }
        const instance = await WebAssembly.instantiate(mod);
        cachedRuntime = buildRuntime(instance);
        return cachedRuntime;
      } catch {
        cachedRuntime = false;
        return null;
      }
    })();
  }
  return initPromise.then(rt => rt !== null);
}

function getRuntime(): WasmRuntime | null {
  if (cachedRuntime === false) return null;
  if (cachedRuntime !== undefined) return cachedRuntime;
  if (typeof WebAssembly === 'undefined') {
    cachedRuntime = false;
    return null;
  }
  // If async instantiation is already in flight (e.g., kicked off on Chromium main thread
  // at app boot), fall back to JS cleanly until ready.
  if (initPromise !== null || syncAttempted) return null;
  syncAttempted = true;
  // Chromium / V8 forbids synchronous WebAssembly.Module compilation of >4 KiB binaries
  // on browser Window main threads (throwing RangeError). Skip the doomed decode+compile
  // attempt on Window threads and kick off async compilation directly once.
  if (typeof window !== 'undefined' && typeof document !== 'undefined') {
    void initWasmAccel();
    return null;
  }
  try {
    const bytes = decodeBase64Bytes(WASM_ACCEL_BASE64);
    const mod = new WebAssembly.Module(bytes);
    const inst = new WebAssembly.Instance(mod);
    cachedRuntime = buildRuntime(inst);
    return cachedRuntime;
  } catch (err) {
    if (err instanceof RangeError) {
      void initWasmAccel();
      return null;
    }
    cachedRuntime = false;
    return null;
  }
}

function ensureBuffer(rt: WasmRuntime, requiredBytes: number): Uint8Array | null {
  if (rt.postingsBorrowed) return null;
  const neededEnd = WASM_ACCEL_DATA_OFFSET + requiredBytes;
  syncViews(rt);
  if (neededEnd > rt.mem.byteLength) {
    const extraPages = Math.ceil((neededEnd - rt.mem.byteLength) / 65_536);
    try {
      rt.exports.memory.grow(extraPages);
      syncViews(rt);
    } catch {
      return null;
    }
  }
  return rt.mem;
}

export function isWasmAccelReady(): boolean {
  return getRuntime() !== null;
}

const shortAsciiPrefix = /^[a-z0-9]{1,2}$/;
const maxPrefixFieldBytes = 2048;
const firstPrefixAt = WASM_ACCEL_PREFIX_OFFSET + maxPrefixFieldBytes + 16;
const prefixPairsAt = firstPrefixAt + 37 * 2;
const prefixCountsAt = WASM_ACCEL_DATA_OFFSET - 512;

// The kernel reserves zero for separators. Digits map to 1..10 and letters to 11..36.
function prefixIndex(c: number) {
  return c <= 57 ? c - 47 : c - 86;
}

function stagePrefixTable(rt: WasmRuntime, codes: Uint16Array): DataView {
  if (rt.stagedPrefixes?.codes === codes) return rt.stagedPrefixes.counts;
  const first = new DataView(rt.mem.buffer, firstPrefixAt, 37 * 2);
  rt.mem.fill(0, firstPrefixAt, prefixPairsAt + 37 * 37);
  for (let i = 0; i < codes.length; i++) {
    const start = prefixIndex(codes[i] & 255);
    const second = codes[i] >>> 8;
    if (second) {
      rt.mem[prefixPairsAt + start * 37 + prefixIndex(second)] = i + 1;
      // Mark pair-only starts without losing a one-character prefix.
      if (first.getInt16(start * 2, true) === 0) first.setInt16(start * 2, -1, true);
    } else {
      first.setInt16(start * 2, i + 1, true);
    }
  }
  const counts = new DataView(rt.mem.buffer, prefixCountsAt, codes.length * 4);
  rt.stagedPrefixes = { codes, counts };
  return counts;
}

/** Snapshot a page's prefixes once. A failed field count leaves the destination unchanged. */
export function prepareFspkPrefixesWasm(prefixes: readonly string[]) {
  const size = prefixes.length;
  if (size === 0 || size > 64) return null;
  const codes = new Uint16Array(size);
  for (let i = 0; i < size; i++) {
    const prefix = prefixes[i];
    if (!shortAsciiPrefix.test(prefix)) return null;
    const code = prefix.charCodeAt(0) | (prefix.length === 2 ? prefix.charCodeAt(1) << 8 : 0);
    if (codes.includes(code)) return null;
    codes[i] = code;
  }
  // Small groups share one copy and use direct SIMD comparisons. Larger ones use one table scan.
  const useTable = size >= 8;
  const pending = new Uint32Array(useTable ? 0 : size);
  return (bytes: Uint8Array, counts: Uint32Array): boolean => {
    const length = bytes.length;
    if (length > maxPrefixFieldBytes || counts.length !== size ||
        !(bytes.buffer instanceof ArrayBuffer) || !(counts.buffer instanceof ArrayBuffer) ||
        ('resizable' in bytes.buffer && bytes.buffer.resizable) ||
        ('resizable' in counts.buffer && counts.buffer.resizable) || counts.buffer === bytes.buffer) return false;
    const rt = getRuntime();
    if (!rt || rt.postingsBorrowed) return false;
    const { fspk_ascii_prefix: count, fspk_ascii_prefix_table: lookup } = rt.exports;
    if (!count || !lookup) return false;
    syncViews(rt);
    const mem = rt.mem;
    if (bytes.buffer === mem.buffer || counts.buffer === mem.buffer) return false;
    // Keep every SIMD load inside this field's scratch, separate from staged posting data.
    const at = WASM_ACCEL_PREFIX_OFFSET;
    mem[at] = 0;
    if (length) mem.set(bytes, at + 1);
    mem.fill(0, at + 1 + length, at + 16 + length);
    // Sampling only chooses the first kernel. Both paths validate the whole field.
    let mixed = length !== 0 && (bytes[0] | bytes[length >>> 1] | bytes[length - 1]) >= 0x80;
    if (!useTable && !mixed) {
      for (let i = 0; i < size; i++) {
        const hits = count(at, length, codes[i] & 255, codes[i] >>> 8);
        if (hits < 0) { mixed = true; break; }
        pending[i] = hits;
      }
      if (!mixed) {
        counts.set(pending);
        return true;
      }
    }
    if (size === 1) {
      const hits = rt.exports.fspk_mixed_prefix?.(at, length, codes[0] & 255, codes[0] >>> 8);
      if (hits === undefined || hits < 0) return false;
      counts[0] = hits;
      return true;
    }
    // A mixed field needs only one validation scan for all of its prefixes.
    const result = stagePrefixTable(rt, codes);
    if (mixed || lookup(at, length, firstPrefixAt, prefixPairsAt, size, prefixCountsAt) !== 0) {
      const check = rt.exports.fspk_mixed_prefix_table;
      if (!check || check(at, length, firstPrefixAt, prefixPairsAt, size, prefixCountsAt) !== 0) return false;
    }
    for (let i = 0; i < size; i++) counts[i] = result.getUint32(i * 4, true);
    return true;
  };
}

export function crc16Wasm(payload: Uint8Array): number | null {
  const rt = getRuntime();
  if (!rt) return null;
  if (payload.byteLength <= WASM_ACCEL_SMALL_SCRATCH_CAP) {
    if (rt.postingsBorrowed) return null;
    syncViews(rt);
    rt.mem.set(payload, WASM_ACCEL_SMALL_SCRATCH_OFFSET);
    return rt.exports.crc16_modbus(WASM_ACCEL_SMALL_SCRATCH_OFFSET, payload.byteLength) & 0xffff;
  }
  const mem = ensureBuffer(rt, payload.byteLength);
  if (!mem) return null;
  rt.stagedShardBuf = null;
  mem.set(payload, WASM_ACCEL_DATA_OFFSET);
  return rt.exports.crc16_modbus(WASM_ACCEL_DATA_OFFSET, payload.byteLength) & 0xffff;
}

export function fnv1a64Wasm(bytes: Uint8Array): bigint | null {
  const rt = getRuntime();
  if (!rt) return null;
  if (bytes.byteLength <= WASM_ACCEL_SMALL_SCRATCH_CAP) {
    if (rt.postingsBorrowed) return null;
    syncViews(rt);
    rt.mem.set(bytes, WASM_ACCEL_SMALL_SCRATCH_OFFSET);
    return BigInt.asUintN(64, rt.exports.fnv1a_64(WASM_ACCEL_SMALL_SCRATCH_OFFSET, bytes.byteLength));
  }
  const mem = ensureBuffer(rt, bytes.byteLength);
  if (!mem) return null;
  rt.stagedShardBuf = null;
  mem.set(bytes, WASM_ACCEL_DATA_OFFSET);
  return BigInt.asUintN(64, rt.exports.fnv1a_64(WASM_ACCEL_DATA_OFFSET, bytes.byteLength));
}

export function murmur32Wasm(bytes: Uint8Array): number | null {
  const rt = getRuntime();
  if (!rt) return null;
  if (bytes.byteLength <= WASM_ACCEL_SMALL_SCRATCH_CAP) {
    if (rt.postingsBorrowed) return null;
    syncViews(rt);
    rt.mem.set(bytes, WASM_ACCEL_SMALL_SCRATCH_OFFSET);
    return rt.exports.murmur3_32(WASM_ACCEL_SMALL_SCRATCH_OFFSET, bytes.byteLength) >>> 0;
  }
  const mem = ensureBuffer(rt, bytes.byteLength);
  if (!mem) return null;
  rt.stagedShardBuf = null;
  mem.set(bytes, WASM_ACCEL_DATA_OFFSET);
  return rt.exports.murmur3_32(WASM_ACCEL_DATA_OFFSET, bytes.byteLength) >>> 0;
}

export function sha256OnceWasm(bytes: Uint8Array): Uint8Array | null {
  const rt = getRuntime();
  if (!rt) return null;
  if (bytes.byteLength + 32 <= WASM_ACCEL_SMALL_SCRATCH_CAP) {
    if (rt.postingsBorrowed) return null;
    syncViews(rt);
    const outOffset = WASM_ACCEL_SMALL_SCRATCH_OFFSET + bytes.byteLength;
    rt.mem.set(bytes, WASM_ACCEL_SMALL_SCRATCH_OFFSET);
    rt.exports.sha256_once(WASM_ACCEL_SMALL_SCRATCH_OFFSET, bytes.byteLength, outOffset);
    return rt.mem.slice(outOffset, outOffset + 32);
  }
  const outOffset = WASM_ACCEL_DATA_OFFSET + bytes.byteLength;
  const mem = ensureBuffer(rt, bytes.byteLength + 32);
  if (!mem) return null;
  rt.stagedShardBuf = null;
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
  if (
    !Number.isInteger(difficulty) || difficulty < 1 || difficulty > 64 ||
    !Number.isInteger(count) || count <= 0 ||
    !Number.isInteger(startNonce) || startNonce < 0 ||
    startNonce > 0x7fff_ffff || count > 0x7fff_ffff - startNonce
  ) {
    return null;
  }
  const rt = getRuntime();
  if (!rt) return null;
  syncViews(rt);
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
    stageFspkShard(rt, mem, shard);

    const u32 = rt.u32;
    const hashesWord = hashesPtr >>> 2;
    for (let i = 0; i < hashes.length; i++) u32[hashesWord + i] = hashes[i] >>> 0;
    if (phraseWidth > 0 && phraseSlots) {
      const i32 = rt.i32;
      const slotsWord = phraseSlotsPtr >>> 2;
      for (let i = 0; i < hashes.length; i++) i32[slotsWord + i] = phraseSlots[i] | 0;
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

    const scoresWord = scoresPtr >>> 3;
    const rowsWord = outRowsPtr >>> 2;
    const spansWord = spansPtr >>> 2;
    return consume(
      rt.f64.subarray(scoresWord, scoresWord + docCount),
      u32.subarray(rowsWord, rowsWord + matched),
      phraseWidth > 0 ? u32.subarray(spansWord, spansWord + spansLen) : undefined,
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
  stageFspkShard(rt, mem, shard);

  const u32 = rt.u32;
  if (hashes.length > 0) {
    const hashesWord = hashesPtr >>> 2;
    for (let i = 0; i < hashes.length; i++) u32[hashesWord + i] = hashes[i] >>> 0;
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

  const totalDocLength = rt.f64[outTotalLenPtr >>> 3];
  const dfsWord = outDfsPtr >>> 2;
  const dfs = hashes.length > 0
    ? u32.slice(dfsWord, dfsWord + hashes.length)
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
    stageFspkShard(rt, mem, shard);
    const u32 = rt.u32;
    const hashesWord = hashesPtr >>> 2;
    for (let i = 0; i < hashes.length; i++) u32[hashesWord + i] = hashes[i] >>> 0;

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
    const tableWord = tablePtr >>> 2;
    const candWord = candRowsPtr >>> 2;
    return consume(
      u32.subarray(tableWord, tableWord + tableWords),
      u32.subarray(candWord, candWord + candCount),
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

/**
 * Validate all FSPK v4 term records and posting lists in Wasm while warming the staged shard cache.
 * Returns 0 on success, 1..13 for exact wire-error codes, or null when Wasm is unavailable.
 */
export function fspkValidatePostingsWasm(
  shard: Uint8Array,
  maxWord: number,
  tfLen: number,
): number | null {
  const rt = getRuntime();
  if (!rt || !rt.exports.fspk_validate_postings) return null;

  const shardPtr = WASM_ACCEL_DATA_OFFSET;
  const rowsPtr = align8(shardPtr + shard.byteLength);
  const totalBytes = rowsPtr + 4096 - WASM_ACCEL_DATA_OFFSET;

  const mem = ensureBuffer(rt, totalBytes);
  if (!mem) return null;
  // Admission always copies fresh bytes (caller buffers may be mutated/reused between validations).
  mem.set(shard, WASM_ACCEL_DATA_OFFSET);
  const rc = rt.exports.fspk_validate_postings(
    shardPtr,
    shard.byteLength,
    maxWord | 0,
    tfLen | 0,
    rowsPtr,
  );
  if (rc === 0) {
    rt.stagedShardBuf = shard.buffer;
    rt.stagedShardOffset = shard.byteOffset;
    rt.stagedShardLength = shard.byteLength;
  } else {
    rt.stagedShardBuf = null;
  }
  return rc;
}

/**
 * Unified single-pass FSPK v4 full-shard admission validator (padding, dictionaries, documents,
 * SIMD128 RFC 3629 UTF-8, tag references, i64 coordinates/timestamps, and postings) while
 * warming the staged shard cache. Always copies fresh shard bytes into linear memory.
 */
export function fspkValidateShardWasm(
  shard: Uint8Array,
  maxWord: number,
  tfLen: number,
  taxLimit: number,
  titleLimit: number,
  maxTags: number,
  tagCount: number,
): number | null {
  const rt = getRuntime();
  if (!rt || !rt.exports.fspk_validate_shard) return null;

  const shardPtr = WASM_ACCEL_DATA_OFFSET;
  const scratchPtr = align8(shardPtr + shard.byteLength);
  const totalBytes = scratchPtr + 4096 + tagCount * 4 - WASM_ACCEL_DATA_OFFSET;

  const mem = ensureBuffer(rt, totalBytes);
  if (!mem) return null;
  // Admission always copies fresh bytes (caller buffers may be mutated/reused between validations).
  mem.set(shard, WASM_ACCEL_DATA_OFFSET);
  const rc = rt.exports.fspk_validate_shard(
    shardPtr,
    shard.byteLength,
    maxWord | 0,
    tfLen | 0,
    taxLimit | 0,
    titleLimit | 0,
    maxTags | 0,
    scratchPtr,
  );
  if (rc === 0) {
    rt.stagedShardBuf = shard.buffer;
    rt.stagedShardOffset = shard.byteOffset;
    rt.stagedShardLength = shard.byteLength;
  } else {
    rt.stagedShardBuf = null;
  }
  return rc;
}

const prefixCodesCache = new WeakMap<readonly string[], Uint16Array | null>();
const EMPTY_FALLBACK_ROWS: readonly number[] = Object.freeze([]);

function compileShortPrefixCodes(prefixes: readonly string[]): Uint16Array | null {
  const cached = prefixCodesCache.get(prefixes);
  if (cached !== undefined) return cached;
  const size = prefixes.length;
  if (size === 0 || size > 64) {
    prefixCodesCache.set(prefixes, null);
    return null;
  }
  const codes = new Uint16Array(size);
  for (let i = 0; i < size; i++) {
    const prefix = prefixes[i];
    if (!shortAsciiPrefix.test(prefix)) {
      prefixCodesCache.set(prefixes, null);
      return null;
    }
    const code = prefix.charCodeAt(0) | (prefix.length === 2 ? prefix.charCodeAt(1) << 8 : 0);
    for (let j = 0; j < i; j++) {
      if (codes[j] === code) {
        prefixCodesCache.set(prefixes, null);
        return null;
      }
    }
    codes[i] = code;
  }
  prefixCodesCache.set(prefixes, codes);
  return codes;
}

export interface FspkShortPrefixLayout {
  readonly docCount: number;
  readonly categoryCount: number;
  readonly tagCount: number;
  readonly docAt: number;
  readonly categoryAt: number;
  readonly tagAt: number;
  readonly tagRefAt: number;
  readonly stringAt: number;
  readonly postingAt: number;
}

/**
 * Scan all categories, tags, titles, and summaries in an admitted FSPK v4 shard for 1..64 short
 * ASCII prefixes in one Wasm SIMD128 call (copying only metadata [docAt..postingAt], or 0 bytes
 * when the shard is already staged). Returns list of document rows requiring rare JS NFKC fallback,
 * or null when Wasm cannot handle the call.
 */
export function fspkShortPrefixShardWasm(
  shard: Uint8Array,
  layout: FspkShortPrefixLayout,
  prefixes: readonly string[],
  output: Uint16Array | Float64Array,
): readonly number[] | null {
  const { docCount, categoryCount, tagCount, docAt, categoryAt, tagAt, tagRefAt, stringAt, postingAt } = layout;
  if (docCount <= 0 || postingAt < docAt || postingAt > shard.byteLength) return null;
  const codes = compileShortPrefixCodes(prefixes);
  if (!codes) return null;
  const pCount = codes.length;
  if (output.length !== pCount * docCount) return null;
  const rt = getRuntime();
  if (!rt || !rt.exports.fspk_short_prefix_shard) return null;
  if (rt.postingsBorrowed) return null;

  const packMode = output instanceof Uint16Array ? 1 : 0;
  const rowStride = pCount * 4;
  const align4 = (n: number): number => (n + 3) & ~3;
  const scratchBytes =
    categoryCount * rowStride +
    align4(categoryCount) +
    tagCount * rowStride +
    align4(tagCount) +
    rowStride * 2;
  const weightsBytes = pCount * docCount * (packMode ? 2 : 8);
  const metaLen = postingAt - docAt;
  const auxBytes = align8(scratchBytes) + align8(weightsBytes) + align8(docCount);
  const needed = align8(metaLen) + auxBytes;
  const mem = ensureBuffer(rt, needed);
  if (!mem) return null;
  if (shard.buffer === mem.buffer || output.buffer === mem.buffer) return null;
  // Always copy the compact metadata slice fresh so in-place caller mutations never read stale bytes.
  rt.stagedShardBuf = null;
  const metaPtr = WASM_ACCEL_DATA_OFFSET;
  mem.set(shard.subarray(docAt, postingAt), metaPtr);
  const scratchPtr = align8(metaPtr + metaLen);

  const outWeightsPtr = align8(scratchPtr + scratchBytes);
  const outFbPtr = align8(outWeightsPtr + weightsBytes);
  if (pCount >= 2) stagePrefixTable(rt, codes);

  const fbCount = rt.exports.fspk_short_prefix_shard(
    metaPtr,
    metaLen,
    docCount,
    categoryCount,
    tagCount,
    categoryAt - docAt,
    tagAt - docAt,
    tagRefAt - docAt,
    stringAt - docAt,
    pCount,
    pCount === 1 ? codes[0] : 0,
    packMode,
    scratchPtr,
    outWeightsPtr,
    outFbPtr,
  );
  if (fbCount < 0) return null;

  if (packMode) {
    (output as Uint16Array).set(rt.u16.subarray(outWeightsPtr >>> 1, (outWeightsPtr >>> 1) + pCount * docCount));
  } else {
    (output as Float64Array).set(rt.f64.subarray(outWeightsPtr >>> 3, (outWeightsPtr >>> 3) + pCount * docCount));
  }
  if (fbCount === 0) return EMPTY_FALLBACK_ROWS;
  const rows: number[] = [];
  for (let row = 0; row < docCount; row++) {
    if (mem[outFbPtr + row] !== 0) rows.push(row);
  }
  return rows;
}
