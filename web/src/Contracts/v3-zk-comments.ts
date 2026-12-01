import { v3Request } from './v3-transport.ts';

export type V3AnonCredentialRoot = Readonly<{
  circuitId: string;
  publicInputLayoutVersion: number;
  epoch: number;
  credentialRoot: string;
  memberCount: number;
  revocationVersion: number;
  revocationRoot: string;
  issuerPublicKeyHash: string;
}>;

export type V3BlindIssuer = Readonly<{
  keyId: string;
  scheme: string;
  nHex: string;
  eHex: string;
  modBytes: number;
  issuerPublicKeyHash: string;
}>;

export type V3UnblindedCredential = Readonly<{
  epoch: number;
  keyId: string;
  credentialMessage: string;
  credentialSignatureHex: string;
}>;

export type V3AnonGovernanceStatus = Readonly<{
  activeKeyId: string;
  nullifierTotal: number;
  nullifierBlocked: number;
  revocationVersion: number;
}>;

export type V3AnonNullifierRecord = Readonly<{
  epoch: number;
  nullifierHash: string;
  articleId: number;
  commentId: number;
  blocked: boolean;
  blockReason: string;
}>;

export type V3Ed25519Keypair = Readonly<{
  publicKeyHex: string;
  privateKeyJwk: JsonWebKey;
}>;

const utf8 = new TextEncoder();

function toHex(bytes: Uint8Array): string {
  return Array.from(bytes, b => b.toString(16).padStart(2, '0')).join('');
}

function fromHex(hex: string): Uint8Array {
  const clean = hex.length % 2 === 0 ? hex : `0${hex}`;
  const out = new Uint8Array(clean.length / 2);
  for (let i = 0; i < out.length; i++) {
    out[i] = Number.parseInt(clean.slice(i * 2, i * 2 + 2), 16);
  }
  return out;
}

function bytesToBigInt(bytes: Uint8Array): bigint {
  return bytes.length === 0 ? 0n : BigInt(`0x${toHex(bytes)}`);
}

function bigIntToBeBytes(value: bigint, length: number): Uint8Array {
  const hex = value.toString(16).padStart(length * 2, '0');
  return fromHex(hex.slice(hex.length - length * 2));
}

function bigIntBitLength(value: bigint): number {
  return value === 0n ? 0 : value.toString(2).length;
}

function modPow(base: bigint, exp: bigint, mod: bigint): bigint {
  let result = 1n;
  let b = ((base % mod) + mod) % mod;
  let e = exp;
  while (e > 0n) {
    if ((e & 1n) === 1n) result = (result * b) % mod;
    e >>= 1n;
    b = (b * b) % mod;
  }
  return result;
}

function modInverse(a: bigint, m: bigint): bigint | null {
  let t = 0n;
  let newT = 1n;
  let r = m;
  let newR = ((a % m) + m) % m;
  while (newR !== 0n) {
    const q = r / newR;
    [t, newT] = [newT, t - q * newT];
    [r, newR] = [newR, r - q * newR];
  }
  if (r !== 1n) return null;
  return t < 0n ? t + m : t;
}

async function sha256(data: Uint8Array): Promise<Uint8Array> {
  const copy = new Uint8Array(data.byteLength);
  copy.set(data);
  return new Uint8Array(await crypto.subtle.digest('SHA-256', copy));
}

async function mgf1Sha256(seed: Uint8Array, length: number): Promise<Uint8Array> {
  const out = new Uint8Array(length);
  let offset = 0;
  for (let counter = 0; offset < length; counter++) {
    const buf = new Uint8Array(seed.length + 4);
    buf.set(seed, 0);
    buf[seed.length] = (counter >>> 24) & 0xff;
    buf[seed.length + 1] = (counter >>> 16) & 0xff;
    buf[seed.length + 2] = (counter >>> 8) & 0xff;
    buf[seed.length + 3] = counter & 0xff;
    const digest = await sha256(buf);
    const take = Math.min(digest.length, length - offset);
    out.set(digest.subarray(0, take), offset);
    offset += take;
  }
  return out;
}

async function emsaPssEncodeSha256(message: Uint8Array, emBits: number): Promise<Uint8Array> {
  const hLen = 32;
  const sLen = 32;
  const emLen = Math.ceil(emBits / 8);
  const mHash = await sha256(message);
  const salt = crypto.getRandomValues(new Uint8Array(sLen));
  const mPrime = new Uint8Array(8 + hLen + sLen);
  mPrime.set(mHash, 8);
  mPrime.set(salt, 8 + hLen);
  const h = await sha256(mPrime);

  const dbLen = emLen - hLen - 1;
  const db = new Uint8Array(dbLen);
  db[dbLen - sLen - 1] = 0x01;
  db.set(salt, dbLen - sLen);

  const dbMask = await mgf1Sha256(h, dbLen);
  for (let i = 0; i < dbLen; i++) db[i] ^= dbMask[i];

  const unusedBits = 8 * emLen - emBits;
  if (unusedBits > 0) db[0] &= 0xff >>> unusedBits;

  const em = new Uint8Array(emLen);
  em.set(db, 0);
  em.set(h, dbLen);
  em[emLen - 1] = 0xbc;
  return em;
}

export async function acquireBlindRsaCredential(
  signal?: AbortSignal,
): Promise<V3UnblindedCredential> {
  const issuer = await v3ZkCommentsApi.blindIssuer(signal);
  const n = BigInt(`0x${issuer.nHex}`);
  const e = BigInt(`0x${issuer.eHex}`);
  const nBits = bigIntBitLength(n);
  const k = issuer.modBytes || Math.ceil(nBits / 8);

  const credentialMessage = `fsus:anon-cred:v1:${toHex(crypto.getRandomValues(new Uint8Array(16)))}`;
  const em = await emsaPssEncodeSha256(utf8.encode(credentialMessage), nBits - 1);
  const m = bytesToBigInt(em);

  let r = 0n;
  let invR: bigint | null = null;
  for (let attempt = 0; attempt < 64; attempt++) {
    const candidate = bytesToBigInt(crypto.getRandomValues(new Uint8Array(k))) % n;
    if (candidate <= 1n) continue;
    invR = modInverse(candidate, n);
    if (invR !== null) {
      r = candidate;
      break;
    }
  }
  if (invR === null) throw new Error('Unable to generate blinding factor');

  const blinded = (m * modPow(r, e, n)) % n;
  const blindedMessageHex = toHex(bigIntToBeBytes(blinded, k));

  const issued = await v3ZkCommentsApi.blindIssue(blindedMessageHex, signal);
  const z = BigInt(`0x${issued.blindSignatureHex}`);
  const unblinded = (z * invR) % n;

  return {
    epoch: issued.epoch,
    keyId: issued.keyId,
    credentialMessage,
    credentialSignatureHex: toHex(bigIntToBeBytes(unblinded, k)),
  };
}

export async function deriveArticleNullifierHex(
  credentialMessage: string,
  articleId: number,
  epoch: number,
): Promise<string> {
  return toHex(await sha256(utf8.encode(`fsus:anon-nullifier:${epoch}:${articleId}:${credentialMessage}`)));
}

export async function generateEd25519MgmtKeypair(): Promise<V3Ed25519Keypair> {
  const pair = await crypto.subtle.generateKey({ name: 'Ed25519' }, true, ['sign', 'verify']) as CryptoKeyPair;
  const rawPub = new Uint8Array(await crypto.subtle.exportKey('raw', pair.publicKey));
  const privateKeyJwk = await crypto.subtle.exportKey('jwk', pair.privateKey);
  return {
    publicKeyHex: toHex(rawPub),
    privateKeyJwk,
  };
}

export async function signAnonMgmtChallenge(
  privateKeyJwk: JsonWebKey,
  commentId: number,
  nonce: string,
  extraMsg: string,
): Promise<string> {
  const key = await crypto.subtle.importKey('jwk', privateKeyJwk, { name: 'Ed25519' }, false, ['sign']);
  const payload = utf8.encode(`fsus:anon-mgmt:${commentId}:${nonce}:${extraMsg}`);
  const sig = new Uint8Array(await crypto.subtle.sign({ name: 'Ed25519' }, key, payload));
  return toHex(sig);
}

export const v3ZkCommentsApi = {
  // Public metadata (credential-free)
  root: (signal?: AbortSignal) =>
    v3Request<V3AnonCredentialRoot>('GET', '/api/binary/anonymous-credential/root', undefined, { signal, credentials: 'omit' }),
  blindIssuer: (signal?: AbortSignal) =>
    v3Request<V3BlindIssuer>('GET', '/api/binary/anonymous-credential/blind-issuer', undefined, { signal, credentials: 'omit' }),

  // Authenticated blind issuance (requires signed-in session cookie, unlinked from unblinded message)
  blindIssue: (blindedMessageHex: string, signal?: AbortSignal) =>
    v3Request<{ keyId: string; epoch: number; blindSignatureHex: string; credentialRoot: string }>(
      'POST',
      '/api/binary/anonymous-credential/blind-issue',
      { blindedMessageHex },
      { signal, credentials: 'same-origin' },
    ),

  // Strictly credential-free anonymous posting & self-management (credentials: 'omit' MANDATORY)
  requestAnonymousTicket: (
    payload: {
      articleId: number;
      scope: string;
      nullifierHash: string;
      epoch: number;
      credentialMessage: string;
      credentialSignatureHex: string;
    },
    signal?: AbortSignal,
  ) =>
    v3Request<{ ticket: string; epoch: number; scope: string; expiresAtUtc: string }>(
      'POST',
      '/api/binary/comment/anonymous-ticket',
      payload,
      { signal, credentials: 'omit' },
    ),

  submitAnonymousComment: (
    payload: {
      ticket: string;
      body: string;
      displayName?: string;
      managementPublicKeyHex: string;
      parentId?: number;
    },
    signal?: AbortSignal,
  ) =>
    v3Request<{ articleId: number; commentId: number; moderationStatus: number; spamScore: number }>(
      'POST',
      '/api/binary/comment/anonymous',
      payload,
      { signal, credentials: 'omit' },
    ),

  mgmtChallenge: (commentId: number, purpose: 'status' | 'edit' | 'delete' | 'appeal', signal?: AbortSignal) =>
    v3Request<{ commentId: number; purpose: string; nonce: string }>(
      'POST',
      `/api/binary/comment/${commentId}/management/challenge`,
      { purpose },
      { signal, credentials: 'omit' },
    ),

  mgmtStatus: (commentId: number, nonce: string, signatureHex: string, signal?: AbortSignal) =>
    v3Request<{ commentId: number; moderationStatus: number; deleted: boolean; version: number }>(
      'POST',
      `/api/binary/comment/${commentId}/management/status`,
      { nonce, signatureHex },
      { signal, credentials: 'omit' },
    ),

  mgmtEdit: (commentId: number, nonce: string, signatureHex: string, content: string, signal?: AbortSignal) =>
    v3Request<{ commentId: number; edited: boolean }>(
      'POST',
      `/api/binary/comment/${commentId}/management/edit`,
      { nonce, signatureHex, content },
      { signal, credentials: 'omit' },
    ),

  mgmtDelete: (commentId: number, nonce: string, signatureHex: string, signal?: AbortSignal) =>
    v3Request<{ commentId: number; deleted: boolean }>(
      'POST',
      `/api/binary/comment/${commentId}/management/delete`,
      { nonce, signatureHex },
      { signal, credentials: 'omit' },
    ),

  mgmtAppeal: (commentId: number, nonce: string, signatureHex: string, reason: string, signal?: AbortSignal) =>
    v3Request<{ commentId: number; appealAccepted: boolean }>(
      'POST',
      `/api/binary/comment/${commentId}/management/appeal`,
      { nonce, signatureHex, reason },
      { signal, credentials: 'omit' },
    ),

  anonymousReport: (commentId: number, reasonCode: string, details?: string, signal?: AbortSignal) =>
    v3Request<{ recorded: boolean; commentId: number; reasonCode: string }>(
      'POST',
      `/api/binary/comment/${commentId}/anonymous-report`,
      { reasonCode, details: details ?? '' },
      { signal, credentials: 'omit' },
    ),

  // Admin Anonymous Governance (requires admin session)
  governanceStatus: (signal?: AbortSignal) =>
    v3Request<V3AnonGovernanceStatus>('GET', '/api/binary/admin/anonymous-governance/status', undefined, { signal }),
  listNullifiers: (signal?: AbortSignal) =>
    v3Request<{ nullifiers: readonly V3AnonNullifierRecord[] }>(
      'GET',
      '/api/binary/admin/anonymous-governance/nullifiers',
      undefined,
      { signal },
    ),
  blockNullifier: (nullifierHash: string, epoch: number, reason: string, signal?: AbortSignal) =>
    v3Request<{ blocked: boolean; nullifierHash: string }>(
      'POST',
      '/api/binary/admin/anonymous-governance/nullifiers/block',
      { nullifierHash, epoch, reason },
      { signal },
    ),
  revokeCredential: (credentialHash: string, epoch: number, signal?: AbortSignal) =>
    v3Request<{ revoked: boolean; epoch: number; revocationVersion: number; revocationRoot: string }>(
      'POST',
      '/api/binary/admin/anonymous-governance/credentials/revoke',
      { credentialHash, epoch },
      { signal },
    ),
};
