import { v3DownloadBlob, v3Request, v3UploadRaw } from './v3-transport.ts';

export type V3PluginRecord = Readonly<{
  id: string;
  runtime: 'js' | 'lua';
  name: string;
  version: string;
  hooks: readonly string[];
  capabilities: readonly string[];
  configJson: string;
  status: string;
  quarantined: boolean;
  errorCount: number;
  updatedAtUtc?: string;
  sourceCode?: string;
}>;

export type V3PluginsListResponse = Readonly<{
  plugins: readonly V3PluginRecord[];
  supportedHooks: readonly string[];
  supportedCapabilities: readonly string[];
}>;

export type V3PluginHookTestResult = Readonly<{
  ok: boolean;
  runtime: string;
  hook: string;
  resultJson: string;
  error: string;
  instructionsUsed: number;
}>;

export type V3ThemeRecord = Readonly<{
  id: string;
  version: string;
  sha384: string;
  manifestJson: string;
  status: string;
  createdAtUtc?: string;
}>;

export type V3FontRecord = Readonly<{
  id: string;
  version: string;
  family: string;
  sha384: string;
  manifestJson: string;
  status: string;
}>;

export type V3CustomizationProfile = Readonly<{
  id: string;
  name: string;
  activeVersion: number;
  draftJson: string;
  updatedAtUtc: string;
}>;

export type V3ArticleTemplate = Readonly<{
  id: string;
  name: string;
  description: string;
  titleTemplate: string;
  bodyTemplate: string;
  tags: readonly string[];
  updatedAtUtc: string;
}>;

export type V3ArticlePin = Readonly<{
  articleId: number;
  pinOrder: number;
  pinnedAtUtc: string;
}>;

export type V3PrepublishResult = Readonly<{
  passed: boolean;
  headingCount: number;
  hasMath: boolean;
  hasCodeFence: boolean;
  sensitiveMatches: number;
  issues: readonly string[];
}>;

export type V3MarkdownPreviewResult = Readonly<{
  html: string;
  toc: readonly Readonly<{ level: number; text: string; slug: string }>[];
  hasMath: boolean;
  hasMermaid: boolean;
  hasCodeFence: boolean;
}>;

export const v3ExtensionsApi = {
  listPlugins: (signal?: AbortSignal) =>
    v3Request<V3PluginsListResponse>('GET', '/api/binary/author/plugins', undefined, { signal }),
  installPlugin: (
    payload: {
      id: string;
      runtime: 'js' | 'lua';
      name: string;
      version: string;
      sourceCode: string;
      hooks: readonly string[];
      capabilities: readonly string[];
      config?: Record<string, unknown>;
    },
    signal?: AbortSignal,
  ) =>
    v3Request<{ installed: boolean; id: string; runtime: string }>('POST', '/api/binary/author/plugins/install', payload, { signal }),
  pluginAction: (
    pluginId: string,
    action: 'enable' | 'disable' | 'quarantine' | 'release' | 'update-config',
    config?: Record<string, unknown>,
    signal?: AbortSignal,
  ) =>
    v3Request<{ ok: boolean; id: string; action: string }>(
      'POST',
      `/api/binary/author/plugins/${encodeURIComponent(pluginId)}/actions`,
      config ? { action, config } : { action },
      { signal },
    ),
  testPluginHook: (
    pluginId: string,
    hook: string,
    payload: Record<string, unknown>,
    signal?: AbortSignal,
  ) =>
    v3Request<V3PluginHookTestResult>(
      'POST',
      `/api/binary/author/plugins/${encodeURIComponent(pluginId)}/actions`,
      { action: 'test-hook', hook, payload },
      { signal },
    ),
  deletePlugin: (pluginId: string, signal?: AbortSignal) =>
    v3Request<{ deleted: boolean; id: string }>(
      'DELETE',
      `/api/binary/author/plugins/${encodeURIComponent(pluginId)}`,
      undefined,
      { signal },
    ),

  listThemes: (signal?: AbortSignal) =>
    v3Request<{ themes: readonly V3ThemeRecord[] }>('GET', '/api/binary/author/ops/themes/registry', undefined, { signal }),
  registerTheme: (payload: { id: string; version: string; css: string; manifest?: Record<string, unknown> }, signal?: AbortSignal) =>
    v3Request<{ registered: boolean; id: string; sha384: string }>('POST', '/api/binary/author/ops/themes/registry', payload, { signal }),
  activateTheme: (themeId: string, signal?: AbortSignal) =>
    v3Request<{ activatedThemeId: string }>('POST', '/api/binary/author/ops/themes/activations', { themeId }, { signal }),

  listFonts: (signal?: AbortSignal) =>
    v3Request<{ fonts: readonly V3FontRecord[] }>('GET', '/api/binary/author/ops/fonts/registry', undefined, { signal }),
  registerFont: (payload: { id: string; version: string; family: string; manifest?: Record<string, unknown> }, signal?: AbortSignal) =>
    v3Request<{ registered: boolean; id: string; sha384: string }>('POST', '/api/binary/author/ops/fonts/registry', payload, { signal }),
  activateFont: (fontId: string, active: boolean, signal?: AbortSignal) =>
    v3Request<{ fontId: string; active: boolean }>('POST', '/api/binary/author/ops/fonts/activations', { fontId, active }, { signal }),

  listCustomizationProfiles: (signal?: AbortSignal) =>
    v3Request<{ profiles: readonly V3CustomizationProfile[] }>('GET', '/api/binary/author/ops/customization/profiles', undefined, { signal }),
  saveCustomizationProfile: (payload: { id: string; name: string; draft: Record<string, unknown> }, signal?: AbortSignal) =>
    v3Request<{ saved: boolean; id: string }>('POST', '/api/binary/author/ops/customization/profiles', payload, { signal }),
  publishCustomizationProfile: (id: string, changeset?: Record<string, unknown>, signal?: AbortSignal) =>
    v3Request<{ published: boolean; id: string; version: number; sha384: string }>(
      'POST',
      `/api/binary/author/ops/customization/profiles/${encodeURIComponent(id)}/publish`,
      changeset ? { changeset } : {},
      { signal },
    ),

  listTemplates: (signal?: AbortSignal) =>
    v3Request<{ templates: readonly V3ArticleTemplate[] }>('GET', '/api/binary/author/templates', undefined, { signal }),
  saveTemplate: (
    payload: { id?: string; name: string; description: string; titleTemplate: string; bodyTemplate: string; tags: readonly string[] },
    signal?: AbortSignal,
  ) =>
    v3Request<{ saved: boolean; id: string }>('POST', '/api/binary/author/templates', payload, { signal }),
  deleteTemplate: (id: string, signal?: AbortSignal) =>
    v3Request<{ deleted: boolean; id: string }>('DELETE', `/api/binary/author/templates/${encodeURIComponent(id)}`, undefined, { signal }),

  listPins: (signal?: AbortSignal) =>
    v3Request<{ pins: readonly V3ArticlePin[] }>('GET', '/api/binary/author/pins', undefined, { signal }),
  pinArticle: (articleId: number, pinOrder: number, signal?: AbortSignal) =>
    v3Request<{ pinned: boolean; articleId: number; pinOrder: number }>(
      'POST',
      `/api/binary/author/articles/${articleId}/pin`,
      { pinOrder },
      { signal },
    ),
  unpinArticle: (articleId: number, signal?: AbortSignal) =>
    v3Request<{ pinned: boolean; articleId: number }>(
      'DELETE',
      `/api/binary/author/articles/${articleId}/pin`,
      undefined,
      { signal },
    ),

  prepublishCheck: (payload: { title: string; body: string; summary?: string }, signal?: AbortSignal) =>
    v3Request<V3PrepublishResult>('POST', '/api/binary/author/prepublish-check', payload, { signal }),
  previewMarkdown: (markdown: string, signal?: AbortSignal) =>
    v3Request<V3MarkdownPreviewResult>('POST', '/api/binary/author/preview', { markdown }, { signal }),

  exportAllZip: (signal?: AbortSignal) =>
    v3DownloadBlob('/api/binary/author/content/export', 'application/zip', signal),
  exportArticleMarkdown: (articleId: number, signal?: AbortSignal) =>
    v3DownloadBlob(`/api/binary/author/articles/${articleId}/export`, 'text/markdown', signal),
  importArticleMarkdown: (
    payload: { title?: string; body?: string; summary?: string; markdown?: string; published?: boolean },
    signal?: AbortSignal,
  ) =>
    v3Request<{ importedCount: number; articleIds: readonly number[] }>('POST', '/api/binary/author/articles/import', payload, { signal }),
  importZipArchive: (bytes: Uint8Array<ArrayBuffer>, signal?: AbortSignal) =>
    v3UploadRaw<{ importedCount: number; articleIds: readonly number[] }>(
      '/api/binary/author/articles/import',
      bytes,
      'application/zip',
      signal,
    ),

  syncVault: (vaultDir?: string, signal?: AbortSignal) =>
    v3Request<{ syncedNow: number; totalSynced: number }>(
      'POST',
      '/api/binary/author/ops/vault/sync',
      vaultDir ? { vaultDir } : {},
      { signal },
    ),
};
