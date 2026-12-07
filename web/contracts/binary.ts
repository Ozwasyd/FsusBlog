const encoder = new TextEncoder();
const decoder = new TextDecoder('utf-8', { fatal: true, ignoreBOM: true });

const HEX_LUT: readonly string[] = Array.from({ length: 256 }, (_, i) => i.toString(16).padStart(2, '0'));
const HEX_NIBBLE = (() => {
  const lut = new Int8Array(128).fill(-1);
  for (let i = 0; i <= 9; i++) lut[48 + i] = i;
  for (let i = 0; i < 6; i++) {
    lut[65 + i] = 10 + i;
    lut[97 + i] = 10 + i;
  }
  return lut;
})();

const hasNativeIsWellFormed =
  typeof (String.prototype as unknown as { isWellFormed?: () => boolean }).isWellFormed === 'function';

function isWellFormedUtf16(value: string): boolean {
  if (hasNativeIsWellFormed) {
    return (value as unknown as { isWellFormed(): boolean }).isWellFormed();
  }
  for (let i = 0; i < value.length; i++) {
    const c = value.charCodeAt(i);
    if ((c & 0xf800) === 0xd800) {
      if (c >= 0xdc00 || i + 1 >= value.length) return false;
      const next = value.charCodeAt(i + 1);
      if ((next & 0xfc00) !== 0xdc00) return false;
      i++;
    }
  }
  return true;
}

export const ZERO_UUID = '00000000-0000-0000-0000-000000000000';

/**
 * Single-pass zero-allocation UTF-8 byte counter that strictly rejects NUL bytes and lone UTF-16
 * surrogates (exact parity with TextEncoder.encode + fatal UTF-8 round-trip decode).
 * Returns -1 when invalid.
 */
export function strictUtf8ByteLength(value: string): number {
  let bytes = 0;
  for (let i = 0; i < value.length; i++) {
    const code = value.charCodeAt(i);
    if (code === 0) return -1;
    if (code < 0x80) {
      bytes += 1;
    } else if (code < 0x800) {
      bytes += 2;
    } else if (code >= 0xd800 && code <= 0xdbff) {
      if (i + 1 >= value.length) return -1;
      const next = value.charCodeAt(i + 1);
      if (next < 0xdc00 || next > 0xdfff) return -1;
      bytes += 4;
      i++;
    } else if (code >= 0xdc00 && code <= 0xdfff) {
      return -1;
    } else {
      bytes += 3;
    }
  }
  return bytes;
}
export const isNonZeroUuid = (value: string): boolean =>
  /^[0-9a-f]{8}(?:-[0-9a-f]{4}){3}-[0-9a-f]{12}$/i.test(value) && value.toLowerCase() !== ZERO_UUID;
export const isValidUnixMs = (value: bigint): boolean => value >= -62_135_596_800_000n && value <= 253_402_300_799_999n;
export const toHex = (bytes: Uint8Array): string => {
  let out = '';
  for (let i = 0; i < bytes.length; i++) out += HEX_LUT[bytes[i]];
  return out;
};
export const dataView = (bytes: Uint8Array): DataView => new DataView(bytes.buffer, bytes.byteOffset, bytes.byteLength);

// Shared 4-byte scratch buffer for zero-allocation endian-safe IEEE-754 float32 decoding.
const F32_BUF = new ArrayBuffer(4);
const F32_U8 = new Uint8Array(F32_BUF);
const F32_DV = new DataView(F32_BUF);

const MIN_VALID_UNIX_MS = -62_135_596_800_000;
const MAX_VALID_UNIX_MS = 253_402_300_799_999;

export class ProtocolError extends Error {
  override readonly name = 'ProtocolError';
}

export class ByteView {
  readonly data: Uint8Array;
  private _view: DataView | undefined;
  private readonly fail: (field: string) => never;

  constructor(data: Uint8Array, fail: (field: string) => never) {
    this.data = data;
    this.fail = fail;
  }

  get view(): DataView {
    return (this._view ??= dataView(this.data));
  }

  get length(): number { return this.data.byteLength; }
  private check(offset: number, length: number, field = 'range'): Uint8Array {
    if (offset < 0 || length < 0 || offset > this.data.byteLength - length) this.fail(field);
    return this.data;
  }
  u8(at: number): number { return this.check(at, 1, 'byte offset')[at]; }
  u16(at: number): number {
    const d = this.check(at, 2, 'uint16 offset');
    return d[at] | (d[at + 1] << 8);
  }
  u32(at: number): number {
    const d = this.check(at, 4, 'uint32 offset');
    return (d[at] | (d[at + 1] << 8) | (d[at + 2] << 16) | (d[at + 3] << 24)) >>> 0;
  }
  i32(at: number): number {
    const d = this.check(at, 4, 'int32 offset');
    return d[at] | (d[at + 1] << 8) | (d[at + 2] << 16) | (d[at + 3] << 24);
  }
  i64(at: number): bigint {
    const d = this.check(at, 8, 'int64 offset');
    const lo = (d[at] | (d[at + 1] << 8) | (d[at + 2] << 16) | (d[at + 3] << 24)) >>> 0;
    const hi = d[at + 4] | (d[at + 5] << 8) | (d[at + 6] << 16) | (d[at + 7] << 24);
    return (BigInt(hi) << 32n) | BigInt(lo);
  }
  f32(at: number): number {
    const d = this.check(at, 4, 'float32 offset');
    F32_U8[0] = d[at];
    F32_U8[1] = d[at + 1];
    F32_U8[2] = d[at + 2];
    F32_U8[3] = d[at + 3];
    return F32_DV.getFloat32(0, true);
  }
  span(offset: number, length: number, field = 'byte slice'): Uint8Array {
    this.check(offset, length, field);
    return this.data.subarray(offset, offset + length);
  }
  sub(start: number, end: number): Uint8Array { return this.span(start, end - start, 'range'); }
  record(offset: number, length: number): ByteView { return new ByteView(this.span(offset, length), this.fail); }
  zero(offset: number, length: number): void {
    const end = offset + length;
    const d = this.check(offset, length, 'reserved bytes');
    for (let i = offset; i < end; i++) {
      if (d[i] !== 0) this.fail('reserved bytes');
    }
  }
  timestamp(at: number, allowZero = true): number {
    const d = this.check(at, 8, 'int64 offset');
    const lo = (d[at] | (d[at + 1] << 8) | (d[at + 2] << 16) | (d[at + 3] << 24)) >>> 0;
    const hi = d[at + 4] | (d[at + 5] << 8) | (d[at + 6] << 16) | (d[at + 7] << 24);
    // Valid Unix ms fits strictly inside safe-integer [-2^46, 2^48]: zero BigInt allocation!
    if (hi < -14468 || hi > 59000) this.fail(allowZero ? 'timestamp' : 'publish timestamp');
    const value = hi * 4294967296 + lo;
    if ((!allowZero && value === 0) || value < MIN_VALID_UNIX_MS || value > MAX_VALID_UNIX_MS) {
      this.fail(allowZero ? 'timestamp' : 'publish timestamp');
    }
    return value;
  }
}

export class PodReader {
  private readonly payload: Uint8Array;
  private offset = 0;

  constructor(payload: Uint8Array) {
    this.payload = payload;
  }

  u8(): number {
    const start = this.offset;
    if (start >= this.payload.length) throw new ProtocolError('Truncated AEDS payload');
    this.offset = start + 1;
    return this.payload[start];
  }

  i32(): number {
    const start = this.offset;
    const p = this.payload;
    if (4 > p.length - start) throw new ProtocolError('Truncated AEDS payload');
    this.offset = start + 4;
    return p[start] | (p[start + 1] << 8) | (p[start + 2] << 16) | (p[start + 3] << 24);
  }

  i32s(limit: number): number[] {
    return this.list(limit, 4, reader => reader.i32());
  }

  list<T>(limit: number, minItemBytes: number, readItem: (reader: PodReader) => T): T[] {
    if (!Number.isSafeInteger(minItemBytes) || minItemBytes < 1)
      throw new ProtocolError('Invalid AEDS item size');
    const count = this.i32();
    if (count < 0 || count > limit || count > (this.payload.length - this.offset) / minItemBytes)
      throw new ProtocolError('Invalid AEDS collection length');
    const out = new Array<T>(count);
    for (let i = 0; i < count; i++) out[i] = readItem(this);
    return out;
  }

  optional<T>(read: (reader: PodReader) => T): T | null {
    return this.bool() ? read(this) : null;
  }

  i64(): bigint {
    const start = this.offset;
    const p = this.payload;
    if (8 > p.length - start) throw new ProtocolError('Truncated AEDS payload');
    this.offset = start + 8;
    const lo = (p[start] | (p[start + 1] << 8) | (p[start + 2] << 16) | (p[start + 3] << 24)) >>> 0;
    const hi = p[start + 4] | (p[start + 5] << 8) | (p[start + 6] << 16) | (p[start + 7] << 24);
    return (BigInt(hi) << 32n) | BigInt(lo);
  }

  bool(): boolean {
    const value = this.u8();
    if (value !== 0 && value !== 1) throw new ProtocolError('Invalid AEDS boolean');
    return value === 1;
  }

  uuid(): string {
    const start = this.offset;
    if (16 > this.payload.length - start) throw new ProtocolError('Truncated AEDS payload');
    this.offset = start + 16;
    const p = this.payload;
    return (
      HEX_LUT[p[start]] + HEX_LUT[p[start + 1]] + HEX_LUT[p[start + 2]] + HEX_LUT[p[start + 3]] + '-' +
      HEX_LUT[p[start + 4]] + HEX_LUT[p[start + 5]] + '-' +
      HEX_LUT[p[start + 6]] + HEX_LUT[p[start + 7]] + '-' +
      HEX_LUT[p[start + 8]] + HEX_LUT[p[start + 9]] + '-' +
      HEX_LUT[p[start + 10]] + HEX_LUT[p[start + 11]] + HEX_LUT[p[start + 12]] +
      HEX_LUT[p[start + 13]] + HEX_LUT[p[start + 14]] + HEX_LUT[p[start + 15]]
    );
  }

  get position(): number { return this.offset; }
  get remaining(): number { return this.payload.length - this.offset; }

  text(limit: number): string {
    const length = this.i32();
    if (length < 0 || length > limit) throw new ProtocolError('Invalid AEDS text length');
    return this.textExact(length);
  }

  textExact(length: number): string {
    if (!Number.isSafeInteger(length) || length < 0) throw new ProtocolError('Invalid AEDS text length');
    if (length === 0) return '';
    const start = this.offset;
    if (length > this.payload.length - start) throw new ProtocolError('Truncated AEDS payload');
    this.offset = start + length;
    return decodeUtf8Slice(this.payload, start, length);
  }

  expectZeros(length: number, onNonZero?: () => never): void {
    if (!Number.isSafeInteger(length) || length < 0) throw new ProtocolError('Invalid AEDS fixed byte length');
    const start = this.offset;
    if (length > this.payload.length - start) throw new ProtocolError('Truncated AEDS payload');
    const end = start + length;
    const p = this.payload;
    for (let i = start; i < end; i++) {
      if (p[i] !== 0) {
        if (onNonZero) onNonZero();
        throw new ProtocolError('Invalid AEDS reserved bytes');
      }
    }
    this.offset = end;
  }

  bytes(limit: number): Uint8Array {
    const length = this.i32();
    if (length < 0 || length > limit) throw new ProtocolError('Invalid AEDS byte collection length');
    return this.take(length);
  }

  fixedBytes(length: number): Uint8Array {
    if (!Number.isSafeInteger(length) || length < 0) throw new ProtocolError('Invalid AEDS fixed byte length');
    return this.take(length);
  }

  finish(): void {
    if (this.offset !== this.payload.length) throw new ProtocolError('Trailing AEDS payload data');
  }

  private take(length: number): Uint8Array {
    const start = this.offset;
    if (length > this.payload.length - start) throw new ProtocolError('Truncated AEDS payload');
    this.offset = start + length;
    return this.payload.subarray(start, this.offset);
  }
}

export class PodWriter {
  private buf: Uint8Array<ArrayBuffer>;
  private len: number;
  private readonly headReserve: number;

  constructor(initialCapacity = 256, headReserve = 0) {
    const cap = Math.max(initialCapacity, headReserve + 64);
    this.buf = new Uint8Array(cap);
    this.headReserve = headReserve;
    this.len = headReserve;
  }

  private ensure(extra: number): void {
    const required = this.len + extra;
    if (required <= this.buf.byteLength) return;
    let nextCap = this.buf.byteLength * 2;
    while (nextCap < required) nextCap *= 2;
    const grown = new Uint8Array(nextCap);
    grown.set(this.buf.subarray(0, this.len), 0);
    this.buf = grown;
  }

  u8(value: number): this {
    if (!Number.isInteger(value) || value < 0 || value > 0xff)
      throw new ProtocolError('Value outside AEDS uint8 range');
    this.ensure(1);
    this.buf[this.len++] = value;
    return this;
  }

  i32(value: number): this {
    if (!Number.isInteger(value) || value < -0x80000000 || value > 0x7fffffff)
      throw new ProtocolError('Value outside AEDS int32 range');
    this.ensure(4);
    const p = this.buf;
    const at = this.len;
    p[at] = value & 0xff;
    p[at + 1] = (value >>> 8) & 0xff;
    p[at + 2] = (value >>> 16) & 0xff;
    p[at + 3] = (value >>> 24) & 0xff;
    this.len = at + 4;
    return this;
  }

  i32s(values: readonly number[], limit: number): this {
    return this.list(values, limit, (writer, value) => writer.i32(value));
  }

  list<T>(values: readonly T[], limit: number, writeItem: (writer: PodWriter, value: T) => void): this {
    if (values.length > limit) throw new ProtocolError('AEDS collection exceeds its item limit');
    this.i32(values.length);
    for (let i = 0; i < values.length; i++) writeItem(this, values[i]);
    return this;
  }

  optional<T>(value: T | null | undefined, writeItem: (writer: PodWriter, value: T) => void): this {
    this.bool(value !== null && value !== undefined);
    if (value !== null && value !== undefined) writeItem(this, value);
    return this;
  }

  i64(value: bigint): this {
    if (BigInt.asIntN(64, value) !== value) throw new ProtocolError('Value outside AEDS int64 range');
    this.ensure(8);
    const lo = Number(value & 0xffffffffn);
    const hi = Number((value >> 32n) & 0xffffffffn);
    const p = this.buf;
    const at = this.len;
    p[at] = lo & 0xff;
    p[at + 1] = (lo >>> 8) & 0xff;
    p[at + 2] = (lo >>> 16) & 0xff;
    p[at + 3] = (lo >>> 24) & 0xff;
    p[at + 4] = hi & 0xff;
    p[at + 5] = (hi >>> 8) & 0xff;
    p[at + 6] = (hi >>> 16) & 0xff;
    p[at + 7] = (hi >>> 24) & 0xff;
    this.len = at + 8;
    return this;
  }

  bool(value: boolean): this {
    this.ensure(1);
    this.buf[this.len++] = value ? 1 : 0;
    return this;
  }

  uuid(value: string): this {
    if (
      value.length !== 36 ||
      value.charCodeAt(8) !== 45 ||
      value.charCodeAt(13) !== 45 ||
      value.charCodeAt(18) !== 45 ||
      value.charCodeAt(23) !== 45
    ) {
      throw new ProtocolError('Invalid AEDS UUID');
    }
    this.ensure(16);
    let outIdx = this.len;
    let i = 0;
    while (i < 36) {
      if (i === 8 || i === 13 || i === 18 || i === 23) {
        i++;
        continue;
      }
      const c1 = value.charCodeAt(i);
      const c2 = value.charCodeAt(i + 1);
      const hi = c1 < 128 ? HEX_NIBBLE[c1] : -1;
      const lo = c2 < 128 ? HEX_NIBBLE[c2] : -1;
      if (hi < 0 || lo < 0) throw new ProtocolError('Invalid AEDS UUID');
      this.buf[outIdx++] = (hi << 4) | lo;
      i += 2;
    }
    this.len = outIdx;
    return this;
  }

  text(value: string, limit: number): this {
    const strLen = value.length;
    if (strLen > limit) throw new ProtocolError('AEDS text exceeds its byte limit');
    if (strLen === 0) {
      this.ensure(4);
      const p = this.buf;
      const at = this.len;
      p[at] = 0;
      p[at + 1] = 0;
      p[at + 2] = 0;
      p[at + 3] = 0;
      this.len = at + 4;
      return this;
    }
    // Zero-WebIDL direct ASCII fast path (skips isWellFormedUtf16, subarray(), and TextEncoder.encodeInto!)
    this.ensure(4 + strLen);
    const lenPos = this.len;
    const base = lenPos + 4;
    const buf = this.buf;
    let ascii = true;
    for (let i = 0; i < strLen; i++) {
      const c = value.charCodeAt(i);
      if (c >= 0x80) {
        ascii = false;
        break;
      }
      buf[base + i] = c;
    }
    if (ascii) {
      buf[lenPos] = strLen & 0xff;
      buf[lenPos + 1] = (strLen >>> 8) & 0xff;
      buf[lenPos + 2] = (strLen >>> 16) & 0xff;
      buf[lenPos + 3] = (strLen >>> 24) & 0xff;
      this.len = base + strLen;
      return this;
    }
    if (!isWellFormedUtf16(value)) throw new ProtocolError('Invalid AEDS source text');
    // Worst-case UTF-8 expansion is 3 bytes per UTF-16 code unit (surrogate pairs = 2 units -> 4 bytes)
    const maxBytes = Math.min(strLen * 3, limit + 4);
    this.ensure(4 + maxBytes);
    const dst = this.buf.subarray(lenPos + 4);
    const result = encoder.encodeInto(value, dst);
    if (result.read < strLen || result.written > limit) {
      throw new ProtocolError('AEDS text exceeds its byte limit');
    }
    const w = result.written;
    const p = this.buf;
    p[lenPos] = w & 0xff;
    p[lenPos + 1] = (w >>> 8) & 0xff;
    p[lenPos + 2] = (w >>> 16) & 0xff;
    p[lenPos + 3] = (w >>> 24) & 0xff;
    this.len = lenPos + 4 + w;
    return this;
  }

  bytes(value: Uint8Array): this {
    return this.i32(value.length).fixedBytes(value);
  }

  fixedBytes(value: Uint8Array): this {
    if (value.byteLength === 0) return this;
    this.ensure(value.byteLength);
    this.buf.set(value, this.len);
    this.len += value.byteLength;
    return this;
  }

  finish(): Uint8Array<ArrayBuffer> {
    return this.buf.slice(this.headReserve, this.len);
  }

  /** Returns an exact-sized ArrayBuffer-backed frame buffer including the reserved header prefix. */
  finishWithHead(): Uint8Array<ArrayBuffer> {
    return this.len === this.buf.byteLength ? this.buf : this.buf.slice(0, this.len);
  }
}

export function writePod(write: (writer: PodWriter) => void): Uint8Array<ArrayBuffer> {
  const writer = new PodWriter();
  write(writer);
  return writer.finish();
}

export function decodePod<T>(
  payload: Uint8Array, read: (reader: PodReader) => T, maxPayload?: number, onLimit?: () => ProtocolError,
): T {
  if (maxPayload !== undefined && payload.length > maxPayload) throw onLimit ? onLimit() : new ProtocolError('AEDS payload exceeds limit');
  const reader = new PodReader(payload);
  const value = read(reader);
  reader.finish();
  return value;
}

export function decodeFixedText(bytes: Uint8Array, onPadding?: () => ProtocolError, requireNull = false): string {
  const end = bytes.indexOf(0);
  if (end < 0) {
    if (requireNull) throw onPadding ? onPadding() : new ProtocolError('Invalid AEDS text padding');
    return decodeUtf8(bytes);
  }
  for (let i = end; i < bytes.length; i++) {
    if (bytes[i] !== 0) throw onPadding ? onPadding() : new ProtocolError('Invalid AEDS text padding');
  }
  return decodeUtf8(bytes.subarray(0, end));
}

function decodeUtf8Slice(data: Uint8Array, start: number, length: number): string {
  if (length === 0) return '';
  // Direct String.fromCharCode for short ASCII (1..16 B) allocates a flat SeqOneByteString
  // without subarray() or WebIDL TextDecoder boundary overhead (~4x faster on tags/locales/handles).
  if (length <= 16) {
    let mask = 0;
    for (let i = start, end = start + length; i < end; i++) mask |= data[i];
    if (mask < 0x80) {
      switch (length) {
        case 1: return String.fromCharCode(data[start]);
        case 2: return String.fromCharCode(data[start], data[start + 1]);
        case 3: return String.fromCharCode(data[start], data[start + 1], data[start + 2]);
        case 4: return String.fromCharCode(data[start], data[start + 1], data[start + 2], data[start + 3]);
        case 5: return String.fromCharCode(data[start], data[start + 1], data[start + 2], data[start + 3], data[start + 4]);
        case 6: return String.fromCharCode(data[start], data[start + 1], data[start + 2], data[start + 3], data[start + 4], data[start + 5]);
        case 7: return String.fromCharCode(data[start], data[start + 1], data[start + 2], data[start + 3], data[start + 4], data[start + 5], data[start + 6]);
        case 8: return String.fromCharCode(data[start], data[start + 1], data[start + 2], data[start + 3], data[start + 4], data[start + 5], data[start + 6], data[start + 7]);
        case 9: return String.fromCharCode(data[start], data[start + 1], data[start + 2], data[start + 3], data[start + 4], data[start + 5], data[start + 6], data[start + 7], data[start + 8]);
        case 10: return String.fromCharCode(data[start], data[start + 1], data[start + 2], data[start + 3], data[start + 4], data[start + 5], data[start + 6], data[start + 7], data[start + 8], data[start + 9]);
        case 11: return String.fromCharCode(data[start], data[start + 1], data[start + 2], data[start + 3], data[start + 4], data[start + 5], data[start + 6], data[start + 7], data[start + 8], data[start + 9], data[start + 10]);
        case 12: return String.fromCharCode(data[start], data[start + 1], data[start + 2], data[start + 3], data[start + 4], data[start + 5], data[start + 6], data[start + 7], data[start + 8], data[start + 9], data[start + 10], data[start + 11]);
        case 13: return String.fromCharCode(data[start], data[start + 1], data[start + 2], data[start + 3], data[start + 4], data[start + 5], data[start + 6], data[start + 7], data[start + 8], data[start + 9], data[start + 10], data[start + 11], data[start + 12]);
        case 14: return String.fromCharCode(data[start], data[start + 1], data[start + 2], data[start + 3], data[start + 4], data[start + 5], data[start + 6], data[start + 7], data[start + 8], data[start + 9], data[start + 10], data[start + 11], data[start + 12], data[start + 13]);
        case 15: return String.fromCharCode(data[start], data[start + 1], data[start + 2], data[start + 3], data[start + 4], data[start + 5], data[start + 6], data[start + 7], data[start + 8], data[start + 9], data[start + 10], data[start + 11], data[start + 12], data[start + 13], data[start + 14]);
        case 16: return String.fromCharCode(data[start], data[start + 1], data[start + 2], data[start + 3], data[start + 4], data[start + 5], data[start + 6], data[start + 7], data[start + 8], data[start + 9], data[start + 10], data[start + 11], data[start + 12], data[start + 13], data[start + 14], data[start + 15]);
      }
    }
  }
  try {
    return decoder.decode(start === 0 && length === data.byteLength ? data : data.subarray(start, start + length));
  } catch {
    throw new ProtocolError('Invalid AEDS UTF-8');
  }
}

export function decodeUtf8(bytes: Uint8Array): string {
  return decodeUtf8Slice(bytes, 0, bytes.byteLength);
}
