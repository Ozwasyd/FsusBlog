import { toHex } from './binary.ts';
import { v3Request } from './v3-transport.ts';

let pqCryptoModulePromise: Promise<typeof import('./pq-crypto.generated.ts')> | null = null;
function loadPqCrypto() {
  return (pqCryptoModulePromise ??= import('./pq-crypto.generated.ts'));
}

export type V3AnonCredentialRoot = Readonly<{
  schemeId?: string;
  circuitId: string;
  algorithm?: string;
  hashAlgorithm?: string;
  publicInputLayoutVersion: number;
  epoch: number;
  credentialRoot: string;
  memberCount: number;
  revocationVersion: number;
  revocationRoot: string;
  issuerPublicKeyHash: string;
  mixWindowMs?: number;
  mixMinBatch?: number;
}>;

export type V3PqIssuer = Readonly<{
  keyId: string;
  scheme: string;
  algorithm: string;
  publicKeyB64: string;
  issuerPublicKeyHash: string;
}>;

export type V3PqCredential = Readonly<{
  epoch: number;
  keyId: string;
  algorithm: string;
  credentialMessage: string;
  credentialSignatureB64: string;
}>;

export type V3AnonGovernanceStatus = Readonly<{
  activeKeyId: string;
  algorithm?: string;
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

export type V3MlDsa65MgmtKeypair = Readonly<{
  algorithm: 'ML_DSA_65';
  publicKeyHex: string;
  seedB64: string;
}>;

const utf8 = new TextEncoder();
const ANON_CRED_CTX = utf8.encode('fsus:anon-cred:v1');
const ANON_MGMT_CTX = utf8.encode('fsus:anon-mgmt:v1');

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

async function sleepAbortable(ms: number, signal?: AbortSignal): Promise<void> {
  signal?.throwIfAborted();
  await new Promise<void>((resolve, reject) => {
    const timer = setTimeout(() => {
      signal?.removeEventListener('abort', onAbort);
      resolve();
    }, ms);
    const onAbort = () => {
      clearTimeout(timer);
      reject(signal?.reason ?? new DOMException('Aborted', 'AbortError'));
    };
    signal?.addEventListener('abort', onAbort, { once: true });
  });
}

/**
 * Two-phase Post-Quantum ML-DSA-65 + SHA-384 Mix-Pool Anonymous Credential Acquisition:
 *   1. Authenticated POST /request submits only claimTagHex = SHA-384(claimSecret) and random credentialTokenHex.
 *   2. Credential-free POST /collect (credentials: 'omit') polls with claimSecretHex until the mix batch releases,
 *      atomically burning the released ticket (zero user_id stored) and verifying the ML-DSA-65 signature locally.
 */
export async function acquirePqMixedCredential(
  signal?: AbortSignal,
): Promise<V3PqCredential> {
  const [root, issuer] = await Promise.all([
    v3ZkCommentsApi.root(signal),
    v3ZkCommentsApi.issuer(signal),
  ]);
  const claimSecret = new Uint8Array(new ArrayBuffer(32));
  crypto.getRandomValues(claimSecret);
  const credentialToken = new Uint8Array(new ArrayBuffer(32));
  crypto.getRandomValues(credentialToken);

  const pq = await loadPqCrypto();
  const claimSecretHex = toHex(claimSecret);
  const claimTagHex = toHex(await pq.sha384OnceWasm(claimSecret));
  const credentialTokenHex = toHex(credentialToken);
  claimSecret.fill(0);
  credentialToken.fill(0);

  const reqRes = await v3ZkCommentsApi.requestCredential(
    { claimTagHex, credentialTokenHex, epoch: root.epoch },
    signal,
  );

  const deadline = Date.now() + Math.max(15_000, (reqRes.mixWindowMs ?? root.mixWindowMs ?? 3_000) * 6);
  for (let attempt = 0; attempt < 40; attempt++) {
    signal?.throwIfAborted();
    const collected = await v3ZkCommentsApi.collectCredential(claimSecretHex, signal);
    if (collected.ready && collected.credentialMessage && collected.credentialSignatureB64) {
      const issuerPk = fromBase64Url(issuer.publicKeyB64);
      const sigBytes = fromBase64Url(collected.credentialSignatureB64);
      const ok = await pq.mlDsa65Verify(
        issuerPk,
        utf8.encode(collected.credentialMessage),
        sigBytes,
        ANON_CRED_CTX,
      );
      if (!ok) {
        throw new Error('Issuer ML-DSA-65 anonymous credential signature verification failed.');
      }
      return {
        epoch: collected.epoch ?? reqRes.epoch,
        keyId: collected.keyId ?? reqRes.keyId,
        algorithm: collected.algorithm ?? 'ML_DSA_65',
        credentialMessage: collected.credentialMessage,
        credentialSignatureB64: collected.credentialSignatureB64,
      };
    }
    if (Date.now() >= deadline) break;
    await sleepAbortable(Math.min(1_000, Math.max(100, collected.retryAfterMs ?? 250)), signal);
  }
  throw new Error('Anonymous credential mix-pool release timed out.');
}

export async function deriveArticleNullifierHex(
  credentialMessage: string,
  articleId: number,
  epoch: number,
): Promise<string> {
  const { sha384OnceWasm } = await loadPqCrypto();
  return toHex(await sha384OnceWasm(utf8.encode(`fsus:anon-nullifier:${epoch}:${articleId}:${credentialMessage}`)));
}

export async function generateMlDsa65MgmtKeypair(): Promise<V3MlDsa65MgmtKeypair> {
  const { mlDsa65GenerateKeypair } = await loadPqCrypto();
  const { seed, publicKey } = await mlDsa65GenerateKeypair();
  try {
    return {
      algorithm: 'ML_DSA_65',
      publicKeyHex: toHex(publicKey),
      seedB64: toBase64Url(seed),
    };
  } finally {
    seed.fill(0);
  }
}

export async function signAnonMgmtChallenge(
  seedB64: string,
  commentId: number,
  nonce: string,
  extraMsg: string,
): Promise<string> {
  const seed = fromBase64Url(seedB64);
  try {
    const { mlDsa65SignFromSeed } = await loadPqCrypto();
    const payload = utf8.encode(`fsus:anon-mgmt:${commentId}:${nonce}:${extraMsg}`);
    const sig = await mlDsa65SignFromSeed(seed, payload, ANON_MGMT_CTX);
    return toBase64Url(sig);
  } finally {
    seed.fill(0);
  }
}

export const v3ZkCommentsApi = {
  // Public metadata (credential-free)
  root: (signal?: AbortSignal) =>
    v3Request<V3AnonCredentialRoot>('GET', '/api/binary/anonymous-credential/root', undefined, { signal, credentials: 'omit' }),
  issuer: (signal?: AbortSignal) =>
    v3Request<V3PqIssuer>('GET', '/api/binary/anonymous-credential/issuer', undefined, { signal, credentials: 'omit' }),

  // Phase 1: Authenticated enqueue into batch/window mix pool
  requestCredential: (
    payload: { claimTagHex: string; credentialTokenHex: string; epoch: number },
    signal?: AbortSignal,
  ) =>
    v3Request<{ queued: boolean; released: boolean; keyId: string; epoch: number; mixWindowMs: number; mixMinBatch: number }>(
      'POST',
      '/api/binary/anonymous-credential/request',
      payload,
      { signal, credentials: 'same-origin' },
    ),

  // Phase 2: Strictly credential-free burn-on-read collection (credentials: 'omit' MANDATORY)
  collectCredential: (claimSecretHex: string, signal?: AbortSignal) =>
    v3Request<{
      ready: boolean;
      released: boolean;
      retryAfterMs?: number;
      epoch?: number;
      keyId?: string;
      algorithm?: string;
      credentialMessage?: string;
      credentialSignatureB64?: string;
    }>(
      'POST',
      '/api/binary/anonymous-credential/collect',
      { claimSecretHex },
      { signal, credentials: 'omit' },
    ),

  // Strictly credential-free anonymous posting & ML-DSA-65 self-management (credentials: 'omit' MANDATORY)
  requestAnonymousTicket: (
    payload: {
      articleId: number;
      scope: string;
      nullifierHash: string;
      epoch: number;
      credentialMessage: string;
      credentialSignatureB64: string;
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

  mgmtStatus: (commentId: number, nonce: string, signatureB64: string, signal?: AbortSignal) =>
    v3Request<{ commentId: number; moderationStatus: number; deleted: boolean; version: number }>(
      'POST',
      `/api/binary/comment/${commentId}/management/status`,
      { nonce, signatureB64 },
      { signal, credentials: 'omit' },
    ),

  mgmtEdit: (commentId: number, nonce: string, signatureB64: string, content: string, signal?: AbortSignal) =>
    v3Request<{ commentId: number; edited: boolean }>(
      'POST',
      `/api/binary/comment/${commentId}/management/edit`,
      { nonce, signatureB64, content },
      { signal, credentials: 'omit' },
    ),

  mgmtDelete: (commentId: number, nonce: string, signatureB64: string, signal?: AbortSignal) =>
    v3Request<{ commentId: number; deleted: boolean }>(
      'POST',
      `/api/binary/comment/${commentId}/management/delete`,
      { nonce, signatureB64 },
      { signal, credentials: 'omit' },
    ),

  mgmtAppeal: (commentId: number, nonce: string, signatureB64: string, reason: string, signal?: AbortSignal) =>
    v3Request<{ commentId: number; appealId: number }>(
      'POST',
      `/api/binary/comment/${commentId}/management/appeal`,
      { nonce, signatureB64, reason },
      { signal, credentials: 'omit' },
    ),

  // Admin governance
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
    v3Request<{ revoked: boolean; revocationVersion: number; revocationRoot: string }>(
      'POST',
      '/api/binary/admin/anonymous-governance/credentials/revoke',
      { credentialHash, epoch },
      { signal },
    ),
};
