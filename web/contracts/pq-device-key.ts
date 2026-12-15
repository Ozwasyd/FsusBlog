import { toHex } from './binary.ts';
import { v3Request } from './v3-transport.ts';
import { WireHeaders } from './wire-constants.generated.ts';

const ML_DSA_65_PK_BYTES = 1952;
const ML_DSA_65_SEED_BYTES = 32;

let pqCryptoModulePromise: Promise<typeof import('./pq-crypto.generated.ts')> | null = null;
function loadPqCrypto() {
  return (pqCryptoModulePromise ??= import('./pq-crypto.generated.ts'));
}

const DB_NAME = 'fsus-pq-device-keys';
const STORE_NAME = 'devices';
const PRIMARY_KEY = 'primary';

const utf8 = new TextEncoder();
const DEVICE_PQ_CTX = utf8.encode('fsus:device-pq:v1');
const DEVICE_PQ_POP_CTX = utf8.encode('fsus:device-pq-pop:v1');

interface StoredDevicePqRecord {
  readonly deviceId: string;
  readonly label: string;
  readonly publicKeyB64: string;
  readonly publicKeySha384Hex: string;
  readonly wrappingKey: CryptoKey;
  readonly iv: Uint8Array;
  readonly wrappedSeed: ArrayBuffer;
  readonly createdAtMs: number;
}

export type LocalDevicePqIdentity = Readonly<{
  deviceId: string;
  label: string;
  publicKeyB64: string;
  publicKeySha384Hex: string;
}>;

export type BoundDevicePqKey = Readonly<{
  deviceId: string;
  label: string;
  algorithm: string;
  publicKeyDigestHex: string;
  createdAtUtc: string;
  lastUsedAtUtc: string;
  revoked: boolean;
  revokedAtUtc: string;
  current: boolean;
}>;

type Uint8ArrayBase64 = Uint8Array & {
  toBase64?: (options?: { alphabet?: 'base64' | 'base64url'; omitPadding?: boolean }) => string;
};
type Uint8ArrayCtorBase64 = typeof Uint8Array & {
  fromBase64?: (value: string, options?: { alphabet?: 'base64' | 'base64url' }) => Uint8Array<ArrayBuffer>;
};

function toBase64Url(bytes: Uint8Array): string {
  const native = (bytes as Uint8ArrayBase64).toBase64;
  if (typeof native === 'function') {
    return native.call(bytes, { alphabet: 'base64url', omitPadding: true });
  }
  let bin = '';
  for (let i = 0; i < bytes.length; i += 16_384) {
    bin += String.fromCharCode(...bytes.subarray(i, i + 16_384));
  }
  return btoa(bin).replace(/\+/g, '-').replace(/\//g, '_').replace(/=+$/, '');
}

function fromBase64Url(value: string): Uint8Array<ArrayBuffer> {
  const native = (Uint8Array as Uint8ArrayCtorBase64).fromBase64;
  if (typeof native === 'function') {
    return native.call(Uint8Array, value, { alphabet: 'base64url' });
  }
  const norm = value.replace(/-/g, '+').replace(/_/g, '/');
  const pad = norm.length % 4 === 0 ? '' : '='.repeat(4 - (norm.length % 4));
  const bin = atob(norm + pad);
  const out = new Uint8Array(new ArrayBuffer(bin.length));
  for (let i = 0; i < bin.length; i++) out[i] = bin.charCodeAt(i);
  return out;
}

function defaultDeviceLabel(): string {
  if (typeof navigator === 'undefined') return 'Browser Device';
  const ua = navigator.userAgent || '';
  if (/Mac OS X|Macintosh/i.test(ua)) return 'macOS Browser';
  if (/Windows/i.test(ua)) return 'Windows Browser';
  if (/Android/i.test(ua)) return 'Android Browser';
  if (/iPhone|iPad/i.test(ua)) return 'iOS Browser';
  if (/Linux/i.test(ua)) return 'Linux Browser';
  return 'Browser Device';
}

function storageAvailable(): boolean {
  return (
    typeof indexedDB !== 'undefined' &&
    typeof crypto !== 'undefined' &&
    typeof crypto.subtle !== 'undefined'
  );
}

function openDeviceDb(): Promise<IDBDatabase> {
  return new Promise((resolve, reject) => {
    const req = indexedDB.open(DB_NAME, 1);
    req.onupgradeneeded = () => {
      const db = req.result;
      if (!db.objectStoreNames.contains(STORE_NAME)) {
        db.createObjectStore(STORE_NAME);
      }
    };
    req.onsuccess = () => resolve(req.result);
    req.onerror = () => reject(req.error ?? new Error('Unable to open PQ device key store'));
  });
}

let cachedDeviceRecord: StoredDevicePqRecord | null | undefined;

async function readStoredRecord(): Promise<StoredDevicePqRecord | null> {
  if (!storageAvailable()) return null;
  if (cachedDeviceRecord !== undefined) return cachedDeviceRecord;
  let db: IDBDatabase | null = null;
  try {
    db = await openDeviceDb();
    const rec = await new Promise<StoredDevicePqRecord | null>((resolve, reject) => {
      const tx = db!.transaction(STORE_NAME, 'readonly');
      const req = tx.objectStore(STORE_NAME).get(PRIMARY_KEY);
      req.onsuccess = () => resolve((req.result as StoredDevicePqRecord | undefined) ?? null);
      req.onerror = () => reject(req.error ?? new Error('Unable to read PQ device key'));
    });
    cachedDeviceRecord = rec;
    return rec;
  } catch {
    return null;
  } finally {
    db?.close();
  }
}

async function writeStoredRecord(record: StoredDevicePqRecord): Promise<void> {
  const db = await openDeviceDb();
  try {
    await new Promise<void>((resolve, reject) => {
      const tx = db.transaction(STORE_NAME, 'readwrite');
      tx.objectStore(STORE_NAME).put(record, PRIMARY_KEY);
      tx.oncomplete = () => resolve();
      tx.onerror = () => reject(tx.error ?? new Error('Unable to persist PQ device key'));
    });
    cachedDeviceRecord = record;
  } finally {
    db.close();
  }
}

export async function clearLocalDevicePqKey(): Promise<void> {
  cachedDeviceRecord = null;
  if (pqCryptoModulePromise) {
    await pqCryptoModulePromise.then(m => m.wipeMlDsa65SignCache()).catch(() => {});
  }
  if (!storageAvailable()) return;
  let db: IDBDatabase | null = null;
  try {
    db = await openDeviceDb();
    await new Promise<void>((resolve, reject) => {
      const tx = db!.transaction(STORE_NAME, 'readwrite');
      tx.objectStore(STORE_NAME).delete(PRIMARY_KEY);
      tx.oncomplete = () => resolve();
      tx.onerror = () => reject(tx.error ?? new Error('Unable to clear PQ device key'));
    });
  } finally {
    db?.close();
  }
}

function wrapAad(deviceId: string): Uint8Array<ArrayBuffer> {
  const raw = utf8.encode(`fsus:device-pq-wrap:v1:${deviceId}`);
  const out = new Uint8Array(new ArrayBuffer(raw.byteLength));
  out.set(raw);
  return out;
}

async function ensureStoredRecord(labelOverride?: string): Promise<StoredDevicePqRecord | null> {
  if (!storageAvailable()) return null;
  const existing = await readStoredRecord();
  if (existing && existing.deviceId && existing.publicKeyB64 && existing.wrappingKey && existing.wrappedSeed) {
    return existing;
  }
  const deviceId = crypto.randomUUID();
  const label = (labelOverride?.trim() || defaultDeviceLabel()).slice(0, 128);
  const pq = await loadPqCrypto();
  const { seed, publicKey } = await pq.mlDsa65GenerateKeypair();
  try {
    // Non-extractable AES-256-GCM wrapping key stays opaque inside IndexedDB / WebCrypto
    const wrappingKey = await crypto.subtle.generateKey(
      { name: 'AES-GCM', length: 256 },
      false,
      ['encrypt', 'decrypt'],
    );
    const iv = new Uint8Array(new ArrayBuffer(12));
    crypto.getRandomValues(iv);
    const wrappedSeed = await crypto.subtle.encrypt(
      { name: 'AES-GCM', iv, additionalData: wrapAad(deviceId) },
      wrappingKey,
      seed,
    );
    const pkDigest = await pq.sha384OnceWasm(publicKey);
    const record: StoredDevicePqRecord = {
      deviceId,
      label,
      publicKeyB64: toBase64Url(publicKey),
      publicKeySha384Hex: toHex(pkDigest),
      wrappingKey,
      iv,
      wrappedSeed,
      createdAtMs: Date.now(),
    };
    await writeStoredRecord(record);
    return record;
  } finally {
    seed.fill(0);
  }
}

async function unwrapSeedAndSign(
  record: StoredDevicePqRecord,
  message: Uint8Array,
  context: Uint8Array,
): Promise<Uint8Array<ArrayBuffer>> {
  const iv = new Uint8Array(new ArrayBuffer(record.iv.byteLength));
  iv.set(record.iv);
  const plainBuf = await crypto.subtle.decrypt(
    { name: 'AES-GCM', iv, additionalData: wrapAad(record.deviceId) },
    record.wrappingKey,
    record.wrappedSeed,
  );
  const seed = new Uint8Array(plainBuf);
  try {
    if (seed.byteLength !== ML_DSA_65_SEED_BYTES) {
      throw new Error('Corrupt wrapped ML-DSA-65 device seed');
    }
    const { mlDsa65SignFromSeed } = await loadPqCrypto();
    return await mlDsa65SignFromSeed(seed, message, context);
  } finally {
    seed.fill(0);
  }
}

export async function getLocalDevicePqIdentity(): Promise<LocalDevicePqIdentity | null> {
  const rec = await readStoredRecord();
  if (!rec) return null;
  return {
    deviceId: rec.deviceId,
    label: rec.label,
    publicKeyB64: rec.publicKeyB64,
    publicKeySha384Hex: rec.publicKeySha384Hex,
  };
}

export async function signDevicePqHeaders(
  challengeToken: string,
  includePublicKey: boolean,
  labelOverride?: string,
): Promise<Record<string, string>> {
  if (!challengeToken || !storageAvailable()) return {};
  const record = includePublicKey
    ? await ensureStoredRecord(labelOverride)
    : await readStoredRecord();
  if (!record) return {};
  const sig = await unwrapSeedAndSign(record, utf8.encode(challengeToken), DEVICE_PQ_CTX);
  const headers: Record<string, string> = {
    [WireHeaders.DevicePqId]: record.deviceId,
    [WireHeaders.DevicePqSig]: toBase64Url(sig),
  };
  if (includePublicKey) {
    headers[WireHeaders.DevicePqPubKey] = record.publicKeyB64;
    headers[WireHeaders.DevicePqLabel] = (labelOverride?.trim() || record.label).slice(0, 128);
  }
  return headers;
}

export async function createDevicePqPopPayload(labelOverride?: string): Promise<{
  deviceId: string;
  label: string;
  devicePublicKeyB64: string;
  deviceSignatureB64: string;
}> {
  const record = await ensureStoredRecord(labelOverride);
  if (!record) {
    throw new Error('Browser IndexedDB and WebCrypto are required for post-quantum device keys.');
  }
  const pkRaw = fromBase64Url(record.publicKeyB64);
  if (pkRaw.byteLength !== ML_DSA_65_PK_BYTES) {
    throw new Error('Stored ML-DSA-65 device public key is invalid.');
  }
  const { sha384OnceWasm } = await loadPqCrypto();
  const pkDigest = await sha384OnceWasm(pkRaw);
  const sig = await unwrapSeedAndSign(record, pkDigest, DEVICE_PQ_POP_CTX);
  return {
    deviceId: record.deviceId,
    label: (labelOverride?.trim() || record.label).slice(0, 128),
    devicePublicKeyB64: record.publicKeyB64,
    deviceSignatureB64: toBase64Url(sig),
  };
}

export const devicePqKeyApi = {
  list: (signal?: AbortSignal) =>
    v3Request<{ devices: readonly BoundDevicePqKey[] }>('GET', '/api/v2/identity/device-pq-keys', undefined, { signal }),

  revoke: (deviceId: string, signal?: AbortSignal) =>
    v3Request<{ revoked: boolean; deviceId: string; terminatedSessions: number }>(
      'POST',
      `/api/v2/identity/device-pq-keys/${encodeURIComponent(deviceId)}/revoke`,
      {},
      { signal },
    ),

  beginEnroll: (label?: string, signal?: AbortSignal) =>
    v3Request<{ enrollCode: string; expiresAtUtc: string }>(
      'POST',
      '/api/v2/identity/device-pq-keys/enroll/begin',
      label ? { label } : {},
      { signal },
    ),

  completeEnroll: async (enrollCode: string, label?: string, signal?: AbortSignal) => {
    const pop = await createDevicePqPopPayload(label);
    return v3Request<{ enrolled: boolean; deviceId: string; algorithm: string }>(
      'POST',
      '/api/v2/identity/device-pq-keys/enroll/complete',
      { enrollCode: enrollCode.trim().toUpperCase(), ...pop },
      { signal, credentials: 'omit' },
    );
  },

  recoverWithRecoveryKey: async (
    recoveryKey: string,
    revokeExisting = false,
    label?: string,
    signal?: AbortSignal,
  ) => {
    const pop = await createDevicePqPopPayload(label);
    return v3Request<{ enrolled: boolean; deviceId: string; algorithm: string }>(
      'POST',
      '/api/v2/identity/device-pq-keys/recover',
      { recoveryKey: recoveryKey.trim(), revokeExisting, ...pop },
      { signal, credentials: 'omit' },
    );
  },
};
