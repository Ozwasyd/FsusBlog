import { START_LOCATION, type Router } from 'vue-router'
import { sendPublicTrafficPageview } from '../contracts/public-traffic-pageview'
import { currentAuthorSession } from './session'

const PUBLIC_ROUTE_NAMES = new Set([
  'home',
  'archive',
  'search',
  'category',
  'tag',
  'article',
  'about',
  'privacy',
  'guidelines',
  'copyright',
])

function canonicalizePublicPath(rawPath: string): string | null {
  if (!rawPath || !rawPath.startsWith('/')) return null
  let path = rawPath.split(/[?#]/, 1)[0] ?? '/'
  while (path.length > 1 && path.endsWith('/')) path = path.slice(0, -1)
  if (path === '/' || path === '/archive' || path === '/search' ||
      path === '/about' || path === '/privacy' || path === '/guidelines' || path === '/copyright') {
    return path
  }
  const artMatch = /^\/articles?\/([1-9]\d{0,9})$/.exec(path)
  if (artMatch) return `/article/${artMatch[1]}`
  const catMatch = /^\/category\/([1-9]\d{0,9})$/.exec(path)
  if (catMatch) return `/category/${catMatch[1]}`
  const tagMatch = /^\/tag\/([1-9]\d{0,9})$/.exec(path)
  if (tagMatch) return `/tag/${tagMatch[1]}`
  return null
}

function trafficMetaEnabled(): boolean {
  return typeof document !== 'undefined' &&
    Boolean(document.head.querySelector('meta[name="fsus-site-traffic"][content="enabled"]'))
}

export function installSpaTrafficBeacon(router: Router): void {
  if (!trafficMetaEnabled()) return
  router.afterEach((to, from, failure) => {
    // Skip failed/cancelled navigations, initial hydration load (already observed on SSR HTML by the server), and same-path updates.
    if (failure || from === START_LOCATION || !from.name || to.path === from.path) return
    // Automatically exclude active administrator sessions from polluting blog metrics.
    if (currentAuthorSession.value) return
    if (!to.name || !PUBLIC_ROUTE_NAMES.has(String(to.name))) return
    const normalized = canonicalizePublicPath(to.path)
    if (!normalized) return
    sendPublicTrafficPageview(normalized)
  })
}
