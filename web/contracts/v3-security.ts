import { v3Request } from './v3-transport.ts';
import { initWasmAccel, solvePowBatchWasm } from './wasm-accel.ts';

export type V3SecurityOverview = Readonly<{
  wafEnabled: boolean;
  readOnlyCircuitBreaker: boolean;
  wafGeneration: number;
  activeRules: number;
  ipListEntries: number;
  riskEvents: number;
  requestsInspected: number;
  requestsBlocked: number;
  requestsChallenged: number;
  crawlerSpoofsBlocked: number;
  adaptivePowDifficulty: number;
  basePowDifficulty: number;
  perceptionV2Enabled: boolean;
}>;

export type V3WafOptions = Readonly<{
  enabled: boolean;
  blockSpoofedCrawlers: boolean;
  basePowDifficulty: number;
  maxPowDifficulty: number;
  riskBlockThreshold: number;
  riskChallengeThreshold: number;
  perceptionV2Enabled: boolean;
  readOnlyCircuitBreaker: boolean;
}>;

export type V3WafRule = Readonly<{
  id: string;
  name: string;
  priority: number;
  action: string;
  enabled: boolean;
  matchJson: string;
  revision: number;
}>;

export type V3WafIpEntry = Readonly<{
  id: string;
  cidr: string;
  reason: string;
}>;

export type V3RiskEvent = Readonly<{
  id: number;
  ip: string;
  path: string;
  action: string;
  ruleId: string;
  score: number;
  occurredAtUtc: string;
}>;

export type V3AuditEntry = Readonly<{
  seq: number;
  stream: string;
  actorId: string;
  actorRole: string;
  action: string;
  targetType: string;
  targetId: string;
  outcome: string;
  detailJson: string;
  entrySha384: string;
  occurredAtUtc: string;
}>;

export type V3AuditSummary = Readonly<{
  totalEntries: number;
  latestSeq: number;
  tipSha384: string;
  latestCheckpointId: number;
}>;

export type V3AuditVerifyResult = Readonly<{
  verified: boolean;
  chainValid: boolean;
  hmacValid: boolean;
  checkedCount: number;
  brokenAtSeq: number;
  tipSha384: string;
}>;

export type V3ChallengeProvider =
  | 'pow_sha384'
  | 'pow_sha256'
  | 'pospace_argon2id_v1'
  | 'human_read_proof_v1'
  | 'passkey_step_up_v1'
  | 'admin_passkey_step_up_v1'
  | 'perception_localization_v2'
  | 'perception_micro_interaction_v2'
  | 'perception_character_v3';

export type V3ChallengeIssueResponse = Readonly<{
  challengeId: string;
  provider: V3ChallengeProvider;
  scope: string;
  salt: string;
  expiresAtUtc: string;
  difficulty?: number;
  difficultyBits?: number;
  memoryKiB?: number;
  timeCost?: number;
  minDwellMs?: number;
  minScrollRatio?: number;
  requiresWebAuthn?: boolean;
  svg?: string;
  radius?: number;
  trackWidth?: number;
  targetOffsetPx?: number;
  tolerancePx?: number;
  audioWavBase64?: string;
}>;

export type V3ChallengeVerifyResponse = Readonly<{
  verified: boolean;
  provider: string;
  passToken: string;
}>;

function leadingZeroBits(bytes: Uint8Array): number {
  let bits = 0;
  for (const b of bytes) {
    if (b === 0) {
      bits += 8;
      continue;
    }
    bits += Math.clz32(b) - 24;
    break;
  }
  return bits;
}

const powEncoder = new TextEncoder();
const emptyPowSuffix = new Uint8Array(0);
const V3_POW_MAX_NONCES = 5_000_000;
const V3_POW_WASM_BATCH = 32_768;
const V3_POW_WORKER_TIMEOUT_MS = 60_000;

export async function solveV3PowSha384(
  salt: string,
  difficulty: number,
  signal?: AbortSignal,
): Promise<string> {
  signal?.throwIfAborted();
  if (difficulty <= 0) return '0';

  const prefix = `${salt}:`;
  if (typeof Worker === 'function') {
    try {
      const { solveSha384PowInWorker } = await import('./pow.ts');
      return await solveSha384PowInWorker(
        { prefix, suffix: '', difficulty, algorithm: 'sha384', maxNonces: V3_POW_MAX_NONCES, timeoutMs: V3_POW_WORKER_TIMEOUT_MS },
        V3_POW_WORKER_TIMEOUT_MS,
        signal,
      );
    } catch (error) {
      if (signal?.aborted) throw error;
      if (error instanceof Error &&
          (error.message === 'The security challenge could not be solved' ||
           error.message === 'The security challenge timed out')) {
        throw new Error('PoW search budget exceeded');
      }
      if (error instanceof Error && error.message === 'The security challenge queue is full') {
        throw error;
      }
    }
  }

  const { solvePowSha384BatchWasm } = await import('./pq-crypto.generated.ts');
  const prefixBytes = powEncoder.encode(prefix);
  let startNonce = 0;
  for (let batch = 0; startNonce < V3_POW_MAX_NONCES; batch++, startNonce += V3_POW_WASM_BATCH) {
    signal?.throwIfAborted();
    const count = Math.min(V3_POW_WASM_BATCH, V3_POW_MAX_NONCES - startNonce);
    const found = await solvePowSha384BatchWasm(prefixBytes, emptyPowSuffix, startNonce, count, difficulty);
    if (found === null) break;
    if (found >= 0) return String(found);
    if ((batch & 3) === 3) await new Promise<void>(resolve => setTimeout(resolve, 0));
  }

  for (let nonce = startNonce; nonce < V3_POW_MAX_NONCES; nonce++) {
    if (nonce % 512 === 0) {
      signal?.throwIfAborted();
      if (nonce > startNonce) await new Promise<void>(resolve => setTimeout(resolve, 0));
    }
    const digest = new Uint8Array(
      await crypto.subtle.digest('SHA-384', powEncoder.encode(`${prefix}${nonce}`)),
    );
    if (leadingZeroBits(digest) >= difficulty) return String(nonce);
  }
  throw new Error('PoW search budget exceeded');
}

export async function solveV3PowSha256(
  salt: string,
  difficulty: number,
  signal?: AbortSignal,
): Promise<string> {
  signal?.throwIfAborted();
  if (difficulty <= 0) return '0';

  const prefix = `${salt}:`;
  if (typeof Worker === 'function') {
    try {
      const { solvePowInWorker } = await import('./pow.ts');
      return await solvePowInWorker(
        { prefix, suffix: '', difficulty, algorithm: 'sha256', maxNonces: V3_POW_MAX_NONCES, timeoutMs: V3_POW_WORKER_TIMEOUT_MS },
        V3_POW_WORKER_TIMEOUT_MS,
        signal,
      );
    } catch (error) {
      if (signal?.aborted) throw error;
      if (error instanceof Error &&
          (error.message === 'The security challenge could not be solved' ||
           error.message === 'The security challenge timed out')) {
        throw new Error('PoW search budget exceeded');
      }
      if (error instanceof Error && error.message === 'The security challenge queue is full') {
        throw error;
      }
      // Fall through to in-thread Wasm/WebCrypto solver if Worker construction is unavailable.
    }
  }

  await initWasmAccel();
  const prefixBytes = powEncoder.encode(prefix);
  let startNonce = 0;
  for (let batch = 0; startNonce < V3_POW_MAX_NONCES; batch++, startNonce += V3_POW_WASM_BATCH) {
    signal?.throwIfAborted();
    const count = Math.min(V3_POW_WASM_BATCH, V3_POW_MAX_NONCES - startNonce);
    const found = solvePowBatchWasm(prefixBytes, emptyPowSuffix, startNonce, count, difficulty);
    if (found === null) break;
    if (found >= 0) return String(found);
    if ((batch & 3) === 3) await new Promise<void>(resolve => setTimeout(resolve, 0));
  }

  for (let nonce = startNonce; nonce < V3_POW_MAX_NONCES; nonce++) {
    if (nonce % 512 === 0) {
      signal?.throwIfAborted();
      if (nonce > startNonce) await new Promise<void>(resolve => setTimeout(resolve, 0));
    }
    const digest = new Uint8Array(
      await crypto.subtle.digest('SHA-256', powEncoder.encode(`${prefix}${nonce}`)),
    );
    if (leadingZeroBits(digest) >= difficulty) return String(nonce);
  }
  throw new Error('PoW search budget exceeded');
}

export const v3SecurityApi = {
  overview: (signal?: AbortSignal) =>
    v3Request<V3SecurityOverview>('GET', '/api/binary/admin/security/overview', undefined, { signal }),
  getOptions: (signal?: AbortSignal) =>
    v3Request<V3WafOptions>('GET', '/api/binary/admin/security/anti-crawler/options', undefined, { signal }),
  saveOptions: (options: Partial<V3WafOptions>, signal?: AbortSignal) =>
    v3Request<{ updated: boolean; generation: number }>('PUT', '/api/binary/admin/security/anti-crawler/options', options, { signal }),
  rollbackOptions: (signal?: AbortSignal) =>
    v3Request<{ rolledBack: boolean; generation: number }>('POST', '/api/binary/admin/security/anti-crawler/options/rollback', {}, { signal }),

  listRules: (signal?: AbortSignal) =>
    v3Request<{ rules: readonly V3WafRule[] }>('GET', '/api/binary/admin/security/anti-crawler/rules', undefined, { signal }),
  saveRule: (
    rule: { id?: string; name: string; priority: number; action: string; enabled: boolean; match: Record<string, unknown> },
    signal?: AbortSignal,
  ) =>
    rule.id
      ? v3Request<{ id: string; action: string; saved: boolean }>(
          'PUT',
          `/api/binary/admin/security/anti-crawler/rules/${encodeURIComponent(rule.id)}`,
          rule,
          { signal },
        )
      : v3Request<{ id: string; action: string; saved: boolean }>(
          'POST',
          '/api/binary/admin/security/anti-crawler/rules',
          rule,
          { signal },
        ),
  deleteRule: (id: string, signal?: AbortSignal) =>
    v3Request<{ deleted: boolean; id: string }>(
      'DELETE',
      `/api/binary/admin/security/anti-crawler/rules/${encodeURIComponent(id)}`,
      undefined,
      { signal },
    ),

  listAllowlist: (signal?: AbortSignal) =>
    v3Request<{ entries: readonly V3WafIpEntry[] }>('GET', '/api/binary/admin/security/anti-crawler/allowlist', undefined, { signal }),
  addAllowlist: (cidr: string, reason: string, signal?: AbortSignal) =>
    v3Request<{ cidr: string; listKind: string; saved: boolean }>(
      'POST',
      '/api/binary/admin/security/anti-crawler/allowlist',
      { cidr, reason },
      { signal },
    ),
  deleteAllowlist: (cidr: string, signal?: AbortSignal) =>
    v3Request<{ deleted: boolean; cidr: string }>(
      'DELETE',
      `/api/binary/admin/security/anti-crawler/allowlist/${encodeURIComponent(cidr)}`,
      undefined,
      { signal },
    ),

  listBlocklist: (signal?: AbortSignal) =>
    v3Request<{ entries: readonly V3WafIpEntry[] }>('GET', '/api/binary/admin/security/anti-crawler/blocklist', undefined, { signal }),
  addBlocklist: (cidr: string, reason: string, signal?: AbortSignal) =>
    v3Request<{ cidr: string; listKind: string; saved: boolean }>(
      'POST',
      '/api/binary/admin/security/anti-crawler/blocklist',
      { cidr, reason },
      { signal },
    ),
  deleteBlocklist: (cidr: string, signal?: AbortSignal) =>
    v3Request<{ deleted: boolean; cidr: string }>(
      'DELETE',
      `/api/binary/admin/security/anti-crawler/blocklist/${encodeURIComponent(cidr)}`,
      undefined,
      { signal },
    ),

  crawlerRangesStatus: (signal?: AbortSignal) =>
    v3Request<{ verifiedCidrCount: number }>('GET', '/api/binary/admin/security/anti-crawler/crawler-ranges/status', undefined, { signal }),
  syncCrawlerRanges: (signal?: AbortSignal) =>
    v3Request<{ synced: boolean; count: number }>('POST', '/api/binary/admin/security/anti-crawler/crawler-ranges/sync', {}, { signal }),

  simulate: (payload: { ip: string; path: string; userAgent: string }, signal?: AbortSignal) =>
    v3Request<{ blocked: boolean; status: number; recommendedPowDifficulty: number }>(
      'POST',
      '/api/binary/admin/security/anti-crawler/simulate',
      payload,
      { signal },
    ),
  listRiskEvents: (signal?: AbortSignal) =>
    v3Request<{ events: readonly V3RiskEvent[] }>('GET', '/api/binary/admin/security/anti-crawler/events', undefined, { signal }),
  resetRiskDimension: (dimension = 'all', signal?: AbortSignal) =>
    v3Request<{ reset: boolean; dimension: string }>(
      'POST',
      `/api/binary/admin/security/risk/${encodeURIComponent(dimension)}/reset`,
      {},
      { signal },
    ),

  issueChallenge: (
    payload: { provider: V3ChallengeProvider; scope?: string; difficulty?: number },
    signal?: AbortSignal,
  ) =>
    v3Request<V3ChallengeIssueResponse>('POST', '/api/binary/security/challenge', payload, { signal }),
  verifyChallenge: (payload: Record<string, unknown>, signal?: AbortSignal) =>
    v3Request<V3ChallengeVerifyResponse>('POST', '/api/binary/security/challenge/verify', payload, { signal }),
  cancelChallenge: (challengeId: string, signal?: AbortSignal) =>
    v3Request<{ cancelled: boolean; challengeId: string }>('POST', '/api/binary/security/challenge/cancel', { challengeId }, { signal }),

  listAudit: (stream?: string, signal?: AbortSignal) => {
    const query = stream ? `?stream=${encodeURIComponent(stream)}` : '';
    return v3Request<{ entries: readonly V3AuditEntry[] }>('GET', `/api/binary/author/audit${query}`, undefined, { signal });
  },
  auditSummary: (signal?: AbortSignal) =>
    v3Request<V3AuditSummary>('GET', '/api/binary/author/audit/summary', undefined, { signal }),
  verifyAuditChain: (seq: number, signal?: AbortSignal) =>
    v3Request<V3AuditVerifyResult>('GET', `/api/binary/author/audit/${seq}/verify`, undefined, { signal }),
  createAuditCheckpoint: (signal?: AbortSignal) =>
    v3Request<{ checkpointId: number; seqTo: number; tipSha384: string }>('POST', '/api/binary/author/audit/checkpoint', {}, { signal }),
};
