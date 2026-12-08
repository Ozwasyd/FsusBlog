export const adminWorkspacePages = [
  { section: 'site', name: 'admin-site', path: '/admin/site', label: 'admin.workspace.site' },
  { section: 'analytics', name: 'admin-analytics', path: '/admin/analytics', label: 'admin.workspace.analytics' },
  { section: 'articles', name: 'admin-articles', path: '/admin/articles', label: 'admin.articles.articles' },
  { section: 'interaction', name: 'admin-interaction', path: '/admin/interaction', label: 'admin.workspace.interaction' },
  { section: 'shield', name: 'admin-shield', path: '/admin/shield', label: 'admin.workspace.shield' },
  { section: 'ops', name: 'admin-ops', path: '/admin/ops', label: 'admin.workspace.ops' },
  { section: 'identity', name: 'admin-identity', path: '/admin/identity', label: 'nav.security' },
] as const

export const adminWorkspaceNavGroups = [
  {
    key: 'site',
    label: 'admin.navGroup.site',
    links: [
      { path: '/admin/site', label: 'admin.workspace.site' },
      { path: '/admin/analytics', label: 'admin.workspace.analytics' },
      { path: '/admin/interaction', label: 'admin.workspace.interaction' },
    ],
  },
  {
    key: 'content',
    label: 'admin.navGroup.content',
    links: [
      { path: '/admin/articles', label: 'admin.articles.articles' },
      { path: '/admin/assets', label: 'nav.assets' },
      { path: '/admin/canvas', label: 'page.canvas' },
    ],
  },
  {
    key: 'security',
    label: 'admin.navGroup.security',
    links: [
      { path: '/admin/shield', label: 'admin.workspace.shield' },
      { path: '/admin/ops', label: 'admin.workspace.ops' },
      { path: '/admin/identity', label: 'nav.security' },
    ],
  },
] as const

export const adminWorkspaceNavLinks = [
  ...adminWorkspaceNavGroups[0].links,
  ...adminWorkspaceNavGroups[1].links,
  ...adminWorkspaceNavGroups[2].links,
] as const

export type AdminWorkspaceSection = typeof adminWorkspacePages[number]['section']

export const adminIdentityTabs = ['overview', 'credentials', 'comments', 'messages'] as const
export type AdminIdentityTab = typeof adminIdentityTabs[number]

export function isAdminIdentityTab(value: unknown): value is AdminIdentityTab {
  return typeof value === 'string' && (adminIdentityTabs as readonly string[]).includes(value)
}

export const adminUserRouteTabMap: Readonly<Record<string, AdminIdentityTab>> = {
  security: 'credentials',
  'own-comments': 'comments',
  messages: 'messages',
}
