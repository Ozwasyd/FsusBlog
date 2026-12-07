import { v3Request } from './v3-transport.ts';

export type V3ClusterNode = Readonly<{
  nodeId: string;
  role: string;
  hostname: string;
  status: string;
  activeRelease: string;
  loadScore: number;
  lastHeartbeatUtc: string;
}>;

export type V3ClusterNodesResponse = Readonly<{
  selfNodeId: string;
  nodes: readonly V3ClusterNode[];
}>;

export type V3ClusterStatus = Readonly<{
  nodeId: string;
  draining: boolean;
  leaseCurrent: boolean;
  redisEnabled: boolean;
  nodeCount: number;
  activeReleaseId: string;
  fenceEpoch: number;
  readOnlyMode: boolean;
}>;

export type V3DeploymentRelease = Readonly<{
  releaseId: string;
  version: string;
  gitSha: string;
  status: string;
  createdAtUtc: string;
}>;

export type V3DeploymentStatus = Readonly<{
  activeReleaseId: string;
  fenceEpoch: number;
  readOnlyMode: boolean;
  circuitBreakerActive: boolean;
  releases: readonly V3DeploymentRelease[];
}>;

export type V3CacheDiagnostics = Readonly<{
  snapshotGeneration: number;
  publishedArticles: number;
  prewarmedArticles: number;
  l1Entries: number;
  l1Hits: number;
  l2Hits: number;
  misses: number;
  invalidations: number;
  redisEnabled: boolean;
  availableMemoryBytes: number;
}>;

export type V3OpsHealth = Readonly<{
  ok: boolean;
  nodeId: string;
  leaseCurrent: boolean;
  dbLatencyMs: number;
  redisEnabled: boolean;
  redisHealthy: boolean;
  otlpEnabled: boolean;
  otlpExportsOk: number;
  readOnlyCircuitBreaker: boolean;
  uptimeMs: number;
  snapshotGeneration: number;
  availableMemoryBytes: number;
}>;

export type V3OpsBackupSummary = Readonly<{
  tableCount: number;
  databaseSizeBytes: number;
  cliBackupCommand: string;
  latestAuditCheckpointId: number;
  latestAuditTipSha256: string;
}>;

export type V3DangerousOpsPolicy = Readonly<{
  requirePasskeyStepUp: boolean;
  requireDualControlModeration: boolean;
  offlineBreakGlassCliOnly: boolean;
  readOnlyCircuitBreaker: boolean;
}>;

export type V3IntegrityReport = Readonly<{
  healthy: boolean;
  expiredSecurityChallenges: number;
  expiredScopedPow: number;
  expiredReaderSessions: number;
  staleClusterNodes: number;
}>;

export type V3AuthorAnalytics = Readonly<{
  totalReads: number;
  siteTrafficViews: number;
  rum: Readonly<{
    beacons: number;
    avgLcpMs: number;
    avgInpMs: number;
    avgCls: number;
    avgTtfbMs: number;
  }>;
  topArticles: readonly Readonly<{ articleId: number; title: string; reads: number }>[];
}>;

export type V3PublicStats = Readonly<{
  publishedArticles: number;
  categories: number;
  tags: number;
  totalReads: number;
  approvedComments: number;
  snapshotGeneration: number;
}>;

export type V3RumBeaconInput = Readonly<{
  route: string;
  lcpMs?: number;
  inpMs?: number;
  cls?: number;
  ttfbMs?: number;
  uaFamily?: string;
  region?: string;
}>;

export const v3OpsApi = {
  clusterNodes: (signal?: AbortSignal) =>
    v3Request<V3ClusterNodesResponse>('GET', '/api/binary/author/ops/cluster/nodes', undefined, { signal }),
  clusterStatus: (signal?: AbortSignal) =>
    v3Request<V3ClusterStatus>('GET', '/api/binary/author/ops/cluster/status', undefined, { signal }),
  drainNode: (nodeId: string, drain: boolean, signal?: AbortSignal) =>
    v3Request<{ nodeId: string; status: string }>('POST', '/api/binary/author/ops/cluster/drain', { nodeId, drain }, { signal }),

  deploymentStatus: (signal?: AbortSignal) =>
    v3Request<V3DeploymentStatus>('GET', '/api/ops/deployment/status', undefined, { signal }),
  activateRelease: (payload: { releaseId: string; version?: string; gitSha?: string }, signal?: AbortSignal) =>
    v3Request<{ activated: boolean; releaseId: string; fenceEpoch: number }>('POST', '/api/ops/deployment/activate', payload, { signal }),
  drainRelease: (releaseId?: string, signal?: AbortSignal) =>
    v3Request<{ draining: boolean; releaseId: string }>('POST', '/api/ops/deployment/drain', releaseId ? { releaseId } : {}, { signal }),
  toggleReadOnlyFence: (readOnly?: boolean, signal?: AbortSignal) =>
    v3Request<{ readOnlyMode: boolean; circuitBreakerActive: boolean; fenceEpoch: number }>(
      'POST',
      '/api/ops/deployment/fence/toggle-readonly',
      readOnly === undefined ? {} : { readOnly },
      { signal },
    ),

  cacheDiagnostics: (signal?: AbortSignal) =>
    v3Request<V3CacheDiagnostics>('GET', '/api/binary/author/cache/diagnostics', undefined, { signal }),
  cacheAction: (action: 'warm' | 'refresh' | 'clear' | 'evict', key?: string, signal?: AbortSignal) =>
    v3Request<{ ok: boolean; action: string; snapshotGeneration: number }>(
      'POST',
      '/api/binary/author/cache/actions',
      key ? { action, key } : { action },
      { signal },
    ),

  health: (signal?: AbortSignal) =>
    v3Request<V3OpsHealth>('GET', '/api/binary/author/ops/health', undefined, { signal }),
  backupSummary: (signal?: AbortSignal) =>
    v3Request<V3OpsBackupSummary>('GET', '/api/binary/author/ops/backup', undefined, { signal }),
  dangerousOpsPolicy: (signal?: AbortSignal) =>
    v3Request<V3DangerousOpsPolicy>('GET', '/api/binary/author/ops/dangerous-operations/policy', undefined, { signal }),
  integrityReport: (signal?: AbortSignal) =>
    v3Request<V3IntegrityReport>('GET', '/api/binary/author/integrity', undefined, { signal }),
  fixIntegrity: (signal?: AbortSignal) =>
    v3Request<V3IntegrityReport>('POST', '/api/binary/author/integrity/fix', {}, { signal }),

  analytics: (signal?: AbortSignal) =>
    v3Request<V3AuthorAnalytics>('GET', '/api/binary/author/analytics', undefined, { signal }),
  publicStats: (signal?: AbortSignal) =>
    v3Request<V3PublicStats>('GET', '/api/binary/stats', undefined, { signal }),
  recentRegions: (signal?: AbortSignal) =>
    v3Request<{ regions: readonly Readonly<{ region: string; hits: number }>[] }>('GET', '/api/binary/stats/regions', undefined, { signal }),
  sendRumBeacon: (beacon: V3RumBeaconInput, signal?: AbortSignal) =>
    v3Request<{ accepted: boolean; beaconId: number }>('POST', '/api/binary/telemetry/rum', beacon, { signal, keepalive: true }),
};
