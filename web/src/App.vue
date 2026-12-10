<script setup lang="ts">
import { computed, defineAsyncComponent, nextTick, onMounted, onUnmounted, ref, watch } from 'vue'
import { RouterLink, RouterView, useRoute, useRouter } from 'vue-router'
import { readThemeMode, subscribeThemeMode, syncThemeMode, writeThemeMode, type ThemeMode } from '@ozwasyd/fsusui/theme'
import { FsusConfigProvider, FsusPublicShell, FsusButton, FsusFormItem, FsusInput } from '@ozwasyd/fsusui'
import { runSiteViewTransition } from './viewTransition'
import { en, zhCN } from '@ozwasyd/fsusui/locale'
import SiteHeaderPreferences from './SiteHeaderPreferences.vue'
import { siteLocale, t } from './siteLocale'
const SiteAuthLayout = defineAsyncComponent(() => import('./SiteAuthLayout.vue'))
const AccountWorkspace = defineAsyncComponent(() => import('./AccountWorkspace.vue'))
import { adminUserRouteTabMap } from './adminWorkspaceRoutes'
import { currentAuthorSession, currentSession, refreshSession, signOut } from './session'
import { observeSiteRefresh, siteRenewalDelay } from './site-refresh-coordination'
import { isSitePageSlug, sitePages } from './sitePageEntry'
import { consumeFallbackRouteFade, findActiveRouteSurface, focusRouteContent } from './routeTransition'
import { applySiteBrand, bumpSiteConfigEpoch, safeBrandAssetUrl, siteBrand, siteConfigEpoch, siteTitle } from './siteBrand'
import { readIndexChrome, type IndexChromeLegal } from './publicChrome'
import navigation from '../../contracts/public-navigation.json' with { type: 'json' }
import { getSiteCompliance, getSiteSeo } from '../contracts/site-config.ts'

const route = useRoute()
const router = useRouter()
const siteAuthPage = computed(() => route.name === 'login' || route.name === 'register')
const searchPage = computed(() => route.name === 'search')
const searchQuery = ref('')
const publicMenuOpen = ref(false)
const publicSearchOpen = ref(false)
const publicMenuButton = ref<InstanceType<typeof FsusButton>>()
const publicSearchButton = ref<InstanceType<typeof FsusButton>>()
const publicSearchField = ref<InstanceType<typeof FsusInput>>()
function closePublicDisclosures(event: KeyboardEvent) {
  if (!publicMenuOpen.value && !publicSearchOpen.value) return
  event.preventDefault()
  const searchWasOpen = publicSearchOpen.value
  publicMenuOpen.value = false
  publicSearchOpen.value = false
  const control = searchWasOpen ? publicSearchButton.value : publicMenuButton.value
  control?.ref?.focus()
}
async function togglePublicSearch() {
  publicSearchOpen.value = !publicSearchOpen.value
  publicMenuOpen.value = false
  if (publicSearchOpen.value) {
    await nextTick()
    publicSearchField.value?.focus()
  }
}
function togglePublicMenu() {
  publicMenuOpen.value = !publicMenuOpen.value
  publicSearchOpen.value = false
}

function parseThemeMode(value: string | undefined): ThemeMode | undefined {
  return value === 'light' || value === 'dark' || value === 'system' ? value : undefined
}
function tryReadThemeMode(): ThemeMode | undefined {
  try { return readThemeMode() } catch { return undefined }
}
const themeMode = ref<ThemeMode>(parseThemeMode(document.documentElement.dataset.themeMode) ?? 'system')
const resolvedTheme = ref<'light' | 'dark'>(document.documentElement.dataset.themeResolved === 'dark' ? 'dark' : resolvedThemeFor(themeMode.value))
let persistedTheme: ThemeMode | undefined = themeMode.value
let themePersisted = true
function resolvedThemeFor(mode: ThemeMode): 'light' | 'dark' {
  if (mode === 'light' || mode === 'dark') return mode
  return window.matchMedia?.('(prefers-color-scheme: dark)').matches ? 'dark' : 'light'
}
function applyTheme(mode: ThemeMode) {
  themeMode.value = mode
  resolvedTheme.value = resolvedThemeFor(mode)
  try { writeThemeMode(mode) } catch { syncThemeMode(mode) }
}
function reconcileTheme() {
  const root = document.documentElement
  const stored = tryReadThemeMode()
  let next = themeMode.value
  if (stored !== undefined) {
    if (themePersisted) {
      persistedTheme = stored
      next = stored
    } else if (stored !== persistedTheme) {
      persistedTheme = stored
      themePersisted = true
      next = stored
    }
  }
  const nextResolved = resolvedThemeFor(next)
  resolvedTheme.value = nextResolved
  if (
    themeMode.value === next
    && root.dataset.themeMode === next
    && root.dataset.themeResolved === nextResolved
    && root.dataset.fsusTheme === nextResolved
    && root.style.colorScheme === nextResolved
  ) return
  themeMode.value = next
  syncThemeMode(next)
}
function useTheme(mode: ThemeMode) {
  if (mode === themeMode.value) return
  const currentResolved = document.documentElement.dataset.themeResolved
  if (!currentResolved || currentResolved === resolvedThemeFor(mode)) {
    applyTheme(mode)
    return
  }
  runSiteViewTransition(async () => {
    applyTheme(mode)
    await nextTick()
  }, { name: 'theme-switch' })
}

const logoutFailure = ref(false)
const navCopy = { home: 'nav.home', archive: 'nav.archive', about: 'nav.about' } as const
const publicNavigation = computed(() => navigation.map(({ key, href }) => ({ key, href, label: t(navCopy[key as keyof typeof navCopy]) })))
const publicShellPaths = new Set([...navigation.map(item => item.href), '/login'])

function navigatePublic(event: MouseEvent) {
  if (event.defaultPrevented || event.button !== 0 || event.metaKey || event.ctrlKey || event.shiftKey || event.altKey) return
  const link = event.target instanceof Element ? event.target.closest('a[href]') : null
  if (!(link instanceof HTMLAnchorElement) || link.hasAttribute('download') || (link.target && link.target !== '_self')) return
  const href = link.getAttribute('href')
  if (href === null || !publicShellPaths.has(href)) return
  event.preventDefault()
  void router.push(href)
}
const adminArea = computed(() => route.meta.adminSection !== undefined)
const adminAuthoringArea = computed(() => route.path.startsWith('/admin/') && route.meta.adminSection === undefined && route.name !== 'missing')
const accountArea = computed(() => route.path.startsWith('/user/') && route.name !== 'missing')
const accountEntryTo = computed(() => currentAuthorSession.value ? '/admin/site' : '/user/identity/mfa')
const accountLinks = computed(() => currentSession.value ? [
  { to: '/user/identity/mfa', label: t('nav.security') },
  { to: '/user/messagebox', label: t('nav.messages') },
  { to: '/user/comments', label: t('page.own-comments') },
] : [])
const authHref = computed(() => currentSession.value ? '' : '/login')
const authLabel = computed(() => t('nav.login'))
watch([currentAuthorSession, () => route.name], ([author, name]) => {
  if (!author || typeof name !== 'string') return
  const tab = adminUserRouteTabMap[name]
  if (tab) void router.replace({ name: 'admin-identity', query: { tab } })
}, { immediate: true })
watch(() => route.path, () => {
  searchQuery.value = ''
  publicMenuOpen.value = false
  publicSearchOpen.value = false
})

const publicContent = ref<HTMLElement>()
const authLayout = ref<InstanceType<typeof SiteAuthLayout>>()
// Fallback pure-opacity fade when native View Transitions are unavailable.
// Modern browsers run FsusUI's route-crossfade via routeTransition.ts.
watch(() => route.path, (_, previous, cleanup) => {
  if (!previous) return
  if (!consumeFallbackRouteFade()) {
    if (!document.documentElement.dataset.fsusblogTransitioning) focusRouteContent()
    return
  }
  const content = siteAuthPage.value
    ? authLayout.value?.content
    : (publicContent.value ?? findActiveRouteSurface())
  focusRouteContent()
  if (!content || typeof content.animate !== 'function') return
  const animation = content.animate([
    { opacity: 0 },
    { opacity: 1 },
  ], { duration: 220, easing: 'cubic-bezier(0, 0, 0.2, 1)' })
  cleanup(() => animation.cancel())
}, { flush: 'post' })

const lifetime = new AbortController()
const initialIndex = route.name === 'home' || route.name === 'archive' || route.name === 'search' ||
  route.name === 'category' || route.name === 'tag'
const indexChrome = initialIndex ? readIndexChrome(document.head) : undefined
const refreshChromeOnRestore = indexChrome !== undefined
const compliance = ref<IndexChromeLegal | null | undefined>(indexChrome?.legal)
const loadedSiteEpoch = ref(indexChrome ? siteConfigEpoch.value : -1)
const siteAuthor = ref(indexChrome?.brand.author ??
  (document.head.querySelector<HTMLMetaElement>('meta[name="author"]')?.content || undefined))
if (indexChrome) applySiteBrand(indexChrome.brand)
const failedBrandUrls = ref<Record<string, boolean>>({})
const liveBrandUrl = (candidate: string) => candidate && !failedBrandUrls.value[candidate] ? candidate : ''
const activeBrandLogoUrl = computed(() => liveBrandUrl(
  resolvedTheme.value === 'dark' ? (siteBrand.value.siteLogoDarkUrl || siteBrand.value.siteLogoUrl) : siteBrand.value.siteLogoUrl,
))
const activeBrandWordmarkUrl = computed(() => liveBrandUrl(siteBrand.value.siteWordmarkUrl))
const activePoliceBadgeUrl = computed(() => liveBrandUrl(
  legal.value?.policeBadgeIconUrl ? safeBrandAssetUrl(legal.value.policeBadgeIconUrl) : '',
))
function markBrandUrlFailed(url: string) {
  if (!url || failedBrandUrls.value[url]) return
  failedBrandUrls.value = { ...failedBrandUrls.value, [url]: true }
}
const legal = computed(() => compliance.value ?? undefined)
const year = new Date().getFullYear()
const copyright = computed(() => {
  const value = legal.value
  const start = value?.copyrightStartYear
  const years = start && start < year ? `${start}–${year}` : year
  const owner = value?.copyrightOwner || siteAuthor.value
  return ['©', years, owner, value?.copyrightText || t('nav.rightsReserved')].filter(Boolean).join(' ')
})
function publicLink(value: string) {
  const url = URL.parse(value)
  return url?.protocol === 'https:' && !url.username && !url.password ? url.href : undefined
}
function contactLink(value: string) {
  return /^[A-Za-z0-9._+@-]+$/.test(value) ? `mailto:${value}` : undefined
}
const sync = () => {
  void refreshSession(lifetime.signal).catch(() => {})
}
const whenVisible = () => { if (document.visibilityState === 'visible') sync() }
const onPageShow = (event: PageTransitionEvent) => {
  reconcileTheme()
  if (event.persisted && refreshChromeOnRestore) bumpSiteConfigEpoch()
  sync()
}
const onVisibilityChange = () => {
  if (document.visibilityState !== 'visible') return
  reconcileTheme()
  sync()
}
const onWindowFocus = () => {
  reconcileTheme()
}
const onStorage = (event: StorageEvent) => {
  try {
    if (event.storageArea && event.storageArea !== window.localStorage) return
  } catch {
    return
  }
  reconcileTheme()
}
let stopThemeMode: (() => void) | undefined
let stopSiteRefresh: (() => void) | undefined
watch([() => currentSession.value?.siteRefresh, () => currentSession.value?.expiresAt],
  ([mode, expiresAt], _, cleanup) => {
    if (mode !== 'persistent' || expiresAt === undefined) return
    const timer = setTimeout(whenVisible, siteRenewalDelay(expiresAt))
    cleanup(() => clearTimeout(timer))
  })
watch([adminArea, adminAuthoringArea], ([admin, authoring], [prevAdmin, prevAuthoring]) => {
  if (admin !== prevAdmin || authoring !== prevAuthoring) sync()
})
watch([() => route.name, siteConfigEpoch], ([name, epoch], _, cleanup) => {
  if (!name || accountArea.value || siteAuthPage.value || adminArea.value || adminAuthoringArea.value) return
  if (loadedSiteEpoch.value === epoch && compliance.value !== undefined && siteAuthor.value !== undefined) return
  const cache = loadedSiteEpoch.value >= 0 && loadedSiteEpoch.value !== epoch ? 'no-store' : undefined
  const request = new AbortController()
  cleanup(() => request.abort())
  void Promise.all([
    getSiteSeo(request.signal, cache).then(value => {
      if (request.signal.aborted) return
      siteAuthor.value = value.author
      failedBrandUrls.value = {}
      applySiteBrand(value)
    }),
    getSiteCompliance(request.signal, cache).then(value => {
      if (!request.signal.aborted) compliance.value = value.enabled ? value : null
    }),
  ]).then(() => {
    if (!request.signal.aborted) loadedSiteEpoch.value = epoch
  }).catch(() => {})
}, { immediate: true })
onMounted(() => {
  stopThemeMode = subscribeThemeMode(detail => {
    themeMode.value = detail.mode
    resolvedTheme.value = detail.resolved
    const stored = tryReadThemeMode()
    if (stored !== undefined) {
      persistedTheme = stored
      themePersisted = stored === detail.mode
    } else {
      themePersisted = false
    }
  })
  reconcileTheme()
  stopSiteRefresh = observeSiteRefresh(() => {
    void refreshSession(lifetime.signal, false).catch(() => {})
  })
  sync()
  window.addEventListener('pageshow', onPageShow)
  window.addEventListener('focus', onWindowFocus)
  window.addEventListener('storage', onStorage)
  document.addEventListener('visibilitychange', onVisibilityChange)
})
onUnmounted(() => {
  lifetime.abort()
  stopThemeMode?.()
  stopSiteRefresh?.()
  window.removeEventListener('pageshow', onPageShow)
  window.removeEventListener('focus', onWindowFocus)
  window.removeEventListener('storage', onStorage)
  document.removeEventListener('visibilitychange', onVisibilityChange)
})

function search(value: string) {
  const query = value.trim()
  searchQuery.value = ''
  void router.push({ name: 'search', query: query ? { q: query } : {} })
}

async function leave() {
  logoutFailure.value = false
  try {
    if (route.name !== 'home' && await router.replace('/')) return
    await signOut(lifetime.signal)
  } catch {
    logoutFailure.value = true
  }
}
</script>

<template>
  <FsusConfigProvider :locale="siteLocale === 'zh-CN' ? zhCN : en">
  <SiteAuthLayout v-if="siteAuthPage" ref="authLayout" :theme-mode="themeMode" @theme="useTheme">
    <RouterView />
  </SiteAuthLayout>
  <RouterView v-else-if="adminArea || route.name === 'private-media' || route.name === 'canvas' || route.name === 'canvas-document'" v-slot="{ Component }">
    <component :is="Component" :theme-mode="themeMode" @theme="useTheme" />
  </RouterView>
  <RouterView v-else-if="adminAuthoringArea" />
  <AccountWorkspace v-else-if="accountArea" home="/" :label="t('nav.accountMenu')" :links="accountLinks"
    :surface="route.name === 'security' || route.name === 'messages' || route.name === 'own-comments' ? 'task' : 'account'" :theme-mode="themeMode" @theme="useTheme">
    <template #actions="{ drawer }">
      <FsusButton v-if="currentSession || logoutFailure" :variant="drawer ? 'default' : 'ghost'" @click="leave">{{ t('nav.logout') }}</FsusButton>
      <RouterLink v-else class="site-header-text-action" to="/login">{{ t('nav.login') }}</RouterLink>
    </template>
    <RouterView />
  </AccountWorkspace>
  <div v-else @click="navigatePublic">
    <a class="skip-link" href="#page-content">{{ t('nav.skip') }}</a>
    <FsusPublicShell class="blog-public-shell"
      v-bind="{ 'data-content-flow': route.name === 'article' || isSitePageSlug(route.name) ? 'content-driven' : 'viewport-stable' }" max-width="64rem">
      <template #header>
        <header class="public-initial-header public-header" @keydown.esc="closePublicDisclosures">
          <div class="public-initial-bar">
            <div class="public-initial-brand-nav">
              <a class="public-initial-brand" href="/">
                <span class="site-brand-mark">
                  <img v-if="activeBrandLogoUrl" class="site-brand-logo" :src="activeBrandLogoUrl" alt="" aria-hidden="true"
                    decoding="async" referrerpolicy="no-referrer" @error="markBrandUrlFailed(activeBrandLogoUrl)">
                  <img v-if="activeBrandWordmarkUrl" class="site-brand-wordmark" :src="activeBrandWordmarkUrl" :alt="siteTitle"
                    decoding="async" referrerpolicy="no-referrer" @error="markBrandUrlFailed(activeBrandWordmarkUrl)">
                  <span v-else class="site-brand-title">{{ siteTitle }}</span>
                </span>
              </a>
              <nav class="public-header-nav" :aria-label="t('nav.primary')">
                <RouterLink v-for="item in publicNavigation" :key="item.key" :to="item.href">{{ item.label }}</RouterLink>
              </nav>
            </div>
            <div class="public-initial-actions">
              <FsusButton v-if="!searchPage" ref="publicSearchButton" variant="ghost" class="site-header-text-action"
                :ariaLabel="t('nav.search')" v-bind="{ 'aria-expanded': publicSearchOpen, 'aria-controls': 'public-header-search' }"
                @click="togglePublicSearch">{{ t('nav.search') }}</FsusButton>
              <div class="public-header-desktop-actions">
                <SiteHeaderPreferences :theme-mode="themeMode" @theme="useTheme" />
                <RouterLink v-if="currentSession" class="site-header-text-action" :to="accountEntryTo">{{ t('nav.security') }}</RouterLink>
                <RouterLink v-if="authHref" class="site-header-text-action" :to="authHref">{{ authLabel }}</RouterLink>
              </div>
              <FsusButton ref="publicMenuButton" class="public-header-menu-trigger site-header-text-action" variant="ghost"
                :ariaLabel="t('nav.menu')" v-bind="{ 'aria-expanded': publicMenuOpen, 'aria-controls': 'public-header-menu' }"
                @click="togglePublicMenu">{{ t('nav.menu') }}</FsusButton>
            </div>
          </div>
          <Transition name="public-header-disclosure">
            <div v-if="publicSearchOpen && !searchPage" class="public-header-disclosure">
              <div class="public-header-disclosure__inner">
                <form id="public-header-search" class="public-header-search"
                  role="search" action="/search" method="GET" @submit.prevent="search(searchQuery)">
                  <FsusFormItem class="public-header-search-field">
                    <template #label><span class="visually-hidden">{{ t('nav.search') }}</span></template>
                    <FsusInput ref="publicSearchField" :model-value="searchQuery" @update:model-value="value => searchQuery = String(value)" type="search" name="q" :placeholder="t('nav.search')" />
                  </FsusFormItem>
                  <FsusButton variant="primary" native-type="submit">{{ t('nav.search') }}</FsusButton>
                  <FsusButton variant="ghost" @click="togglePublicSearch">{{ t('nav.cancel') }}</FsusButton>
                </form>
              </div>
            </div>
          </Transition>
          <Transition name="public-header-disclosure">
            <div v-if="publicMenuOpen" class="public-header-disclosure">
              <div class="public-header-disclosure__inner">
                <nav id="public-header-menu" class="public-header-menu" :aria-label="t('nav.primary')">
                  <div class="public-menu-links">
                    <RouterLink v-for="item in publicNavigation" :key="item.key" :to="item.href">{{ item.label }}</RouterLink>
                  </div>
                  <div v-if="currentSession || authHref" class="public-menu-links public-menu-account-links">
                    <RouterLink v-if="currentSession" :to="accountEntryTo">{{ t('nav.security') }}</RouterLink>
                    <RouterLink v-if="authHref" :to="authHref">{{ authLabel }}</RouterLink>
                  </div>
                  <div class="public-menu-preferences"><SiteHeaderPreferences mobile :theme-mode="themeMode" @theme="useTheme" /></div>
                </nav>
              </div>
            </div>
          </Transition>
        </header>
      </template>
      <div id="page-content" ref="publicContent" tabindex="-1">
        <div v-if="logoutFailure" class="reading-column editor-shell-error" role="alert">
          {{ t('nav.logoutFailed') }}
          <FsusButton variant="ghost" @click="leave">{{ t('nav.retry') }}</FsusButton>
        </div>
        <RouterView />
      </div>
      <template #footer>
        <div class="reading-column site-footer-shell">
          <div class="site-footer">
            <strong class="site-footer-brand">{{ siteTitle }}</strong>
            <a class="site-footer-top" href="#">{{ t('nav.top') }}</a>
            <p class="site-footer-copyright">{{ copyright }}</p>
            <div class="site-footer-links">
              <nav class="site-policy-links" :aria-label="t('nav.policies')">
                <RouterLink v-for="(_, slug) in sitePages" :key="slug" :to="{ name: slug }">{{ t(`policy.${slug}`) }}</RouterLink>
              </nav>
              <div v-if="legal" class="site-policy-links site-compliance-links" :aria-label="t('nav.compliance')">
                <a v-if="legal.contentLicenseName && publicLink(legal.contentLicenseUrl)" :href="publicLink(legal.contentLicenseUrl)">{{ legal.contentLicenseName }}</a>
                <span v-else-if="legal.contentLicenseName">{{ legal.contentLicenseName }}</span>
                <template v-if="legal.regionMode === 'mainland-cn'">
                  <a v-if="legal.icpRecordNumber && publicLink(legal.icpRecordUrl)" :href="publicLink(legal.icpRecordUrl)">{{ legal.icpRecordNumber }}</a>
                  <a v-if="legal.policeRecordNumber && publicLink(legal.policeRecordUrl)" :href="publicLink(legal.policeRecordUrl)" class="site-police-link">
                    <img v-if="activePoliceBadgeUrl" class="site-police-badge" :src="activePoliceBadgeUrl" alt="" aria-hidden="true"
                      decoding="async" referrerpolicy="no-referrer" @error="markBrandUrlFailed(activePoliceBadgeUrl)">
                    <span>{{ legal.policeRecordNumber }}</span>
                  </a>
                </template>
                <span v-if="legal.operatorName">{{ legal.operatorName }}</span>
                <a v-if="legal.contactEmail && contactLink(legal.contactEmail)" :href="contactLink(legal.contactEmail)">{{ legal.contactEmail }}</a>
              </div>
            </div>
          </div>
        </div>
      </template>
    </FsusPublicShell>
  </div>
  </FsusConfigProvider>
</template>
