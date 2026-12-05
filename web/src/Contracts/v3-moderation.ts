import { v3Request } from './v3-transport.ts';

export type V3PublicCommentPolicy = Readonly<{
  globalEnabled: boolean;
  allowAnonymous: boolean;
  requirePreModeration: boolean;
  region: string;
  articleMode?: string;
  articleAllowAnonymous?: boolean;
  articlePreModeration?: boolean;
  maxDepth?: number;
}>;

export type V3ModerationOverview = Readonly<{
  pendingComments: number;
  enabledDictionaries: number;
  sensitiveWordCount: number;
  adWordCount: number;
  regionPolicyCount: number;
  modelId: string;
  modelThreshold: number;
  generation: number;
}>;

export type V3ModerationRuntimeStatus = Readonly<{
  globalCommentsEnabled: boolean;
  globalAnonymousEnabled: boolean;
  globalPreModeration: boolean;
  filterGeneration: number;
  sensitiveTerms: number;
  adTerms: number;
}>;

export type V3FilterDictionary = Readonly<{
  id: string;
  kind: string;
  name: string;
  enabled: boolean;
  currentVersion: number;
  wordCount: number;
  sha384: string;
}>;

export type V3AntiSpamModelStatus = Readonly<{
  modelId: string;
  version: number;
  threshold: number;
  bias: number;
  tokenCount: number;
}>;

export type V3ReplayPreviewResult = Readonly<{
  blocked: boolean;
  requiresModeration: boolean;
  spamScore: number;
  reason: string;
  matchedSensitive: readonly string[];
  matchedAd: readonly string[];
}>;

export type V3RegionLegalPolicy = Readonly<{
  regionCode: string;
  commentMode: string;
  requirePreModeration: boolean;
  allowAnonymous: boolean;
  autoBlockKeywords: boolean;
}>;

export type V3ArticleCommentPolicy = Readonly<{
  articleId: number;
  commentMode: string;
  allowAnonymous: boolean;
  requirePreModeration: boolean;
  maxDepth: number;
}>;

export const v3ModerationApi = {
  publicCommentPolicy: (articleId?: number, signal?: AbortSignal) => {
    const query = articleId ? `?articleId=${articleId}` : '';
    return v3Request<V3PublicCommentPolicy>('GET', `/api/binary/comment/policy${query}`, undefined, { signal, credentials: 'omit' });
  },

  overview: (signal?: AbortSignal) =>
    v3Request<V3ModerationOverview>('GET', '/api/binary/author/moderation/overview', undefined, { signal }),
  runtimeStatus: (signal?: AbortSignal) =>
    v3Request<V3ModerationRuntimeStatus>('GET', '/api/binary/author/moderation/runtime/status', undefined, { signal }),
  updateGlobalState: (
    payload: { globalCommentsEnabled?: boolean; globalAnonymousEnabled?: boolean; globalPreModeration?: boolean },
    signal?: AbortSignal,
  ) =>
    v3Request<{ updated: boolean; generation: number }>('POST', '/api/binary/author/moderation/runtime/global-state', payload, { signal }),
  upsertRegionPolicy: (policy: V3RegionLegalPolicy, signal?: AbortSignal) =>
    v3Request<{ regionCode: string; commentMode: string; updated: boolean }>(
      'POST',
      '/api/binary/author/moderation/runtime/region-state',
      policy,
      { signal },
    ),

  listDictionaries: (signal?: AbortSignal) =>
    v3Request<{ dictionaries: readonly V3FilterDictionary[]; generation: number }>(
      'GET',
      '/api/binary/author/moderation/dictionaries',
      undefined,
      { signal },
    ),
  reloadDictionary: (
    payload?: { id?: string; kind?: 'sensitive' | 'ad'; name?: string; content?: string; note?: string },
    signal?: AbortSignal,
  ) =>
    v3Request<{ reloaded: boolean; generation: number; sensitiveTerms: number; adTerms: number }>(
      'POST',
      '/api/binary/author/moderation/dictionaries/reload',
      payload ?? {},
      { signal },
    ),
  toggleDictionary: (dictionaryId: string, enable: boolean, signal?: AbortSignal) =>
    v3Request<{ id: string; enabled: boolean }>(
      'POST',
      `/api/binary/author/moderation/dictionaries/${encodeURIComponent(dictionaryId)}/${enable ? 'enable' : 'disable'}`,
      {},
      { signal },
    ),
  rollbackDictionary: (id: string, version: number, signal?: AbortSignal) =>
    v3Request<{ id: string; rolledBackTo: number }>(
      'POST',
      '/api/binary/author/moderation/dictionaries/rollback',
      { id, version },
      { signal },
    ),

  modelStatus: (signal?: AbortSignal) =>
    v3Request<V3AntiSpamModelStatus>('GET', '/api/binary/author/moderation/model/status', undefined, { signal }),
  reloadModel: (
    payload?: { id?: string; version?: number; threshold?: number; weights?: Record<string, unknown> },
    signal?: AbortSignal,
  ) =>
    v3Request<{ reloaded: boolean; modelId: string; threshold: number }>(
      'POST',
      '/api/binary/author/moderation/model/reload',
      payload ?? {},
      { signal },
    ),
  rollbackModel: (id: string, signal?: AbortSignal) =>
    v3Request<{ rolledBackTo: string }>('POST', '/api/binary/author/moderation/model/rollback', { id }, { signal }),
  replayPreview: (
    payload: { text: string; regionCode?: string; articleId?: number; anonymous?: boolean },
    signal?: AbortSignal,
  ) =>
    v3Request<V3ReplayPreviewResult>('POST', '/api/binary/author/moderation/replay/preview', payload, { signal }),

  listRegionPolicies: (signal?: AbortSignal) =>
    v3Request<{ policies: readonly V3RegionLegalPolicy[] }>('GET', '/api/binary/author/moderation/policies', undefined, { signal }),
  previewEffectivePolicy: (regionCode: string, signal?: AbortSignal) =>
    v3Request<V3RegionLegalPolicy>('POST', '/api/binary/author/moderation/effective-policy/preview', { regionCode }, { signal }),

  getArticlePolicy: (articleId: number, signal?: AbortSignal) =>
    v3Request<V3ArticleCommentPolicy>('GET', `/api/binary/author/moderation/articles/${articleId}/comment-policy`, undefined, { signal }),
  saveArticlePolicy: (policy: V3ArticleCommentPolicy, signal?: AbortSignal) =>
    v3Request<{ articleId: number; commentMode: string; updated: boolean }>(
      'PUT',
      `/api/binary/author/moderation/articles/${policy.articleId}/comment-policy`,
      policy,
      { signal },
    ),
  updateThreadPolicy: (
    articleId: number,
    rootId: string,
    payload: { locked: boolean; slowModeSeconds: number; reason: string },
    signal?: AbortSignal,
  ) =>
    v3Request<{ articleId: number; rootCommentId: number; locked: boolean }>(
      'PUT',
      `/api/binary/author/moderation/articles/${articleId}/comment-threads/${encodeURIComponent(rootId)}`,
      payload,
      { signal },
    ),
};
