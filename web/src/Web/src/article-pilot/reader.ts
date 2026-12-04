import { readPublicArticle } from '../../../Contracts/client'
import { fetchPublicArticleMedia, managedArticleCoverDigest } from '../../../Contracts/published-media'
import { publicRelatedReading } from '../../../Contracts/related-reading'
import { getSiteCompliance, getSiteSeo } from '../../../Contracts/site-config'
import { safeBrandAssetUrl } from '../brandAssetUrl'
import { refreshSiteAuthority } from '../site-refresh-coordination'
import { observeVisibleArticleRead, type ArticleCoordinate } from '../visible-article-read'
import { readingText, type PublicMessage, type ReadingLocale } from './locale'
import { startReaderComments } from './reader-comments'
import { readerPreferences } from './reader-preferences'
import { observeReaderReadiness } from './reader-readiness'

const root = document.querySelector<HTMLElement>('[data-fsus-article-pilot]')
const themeKey = 'fsus.ui.themeMode'
const themeMedia = matchMedia('(prefers-color-scheme: dark)')
const meta = (name: string) => document.head.querySelector<HTMLMetaElement>(`meta[name="${name}"]`)?.content

function setupReader(root: HTMLElement, coordinate: ArticleCoordinate, signal: AbortSignal) {
  const savedLocale = document.cookie.split(';').map(part => part.trim()).find(part => part.startsWith('fsus_locale='))?.slice(12)
  const locale: ReadingLocale = savedLocale === 'en' ? 'en' : 'zh-CN'
  const text = (key: PublicMessage, params?: Record<string, string | number>) => readingText(locale, key, params)
  const html = document.documentElement
  html.lang = locale
  const localeMeta = document.head.querySelector<HTMLMetaElement>('meta[name="fsus-locale"]')
  if (localeMeta) localeMeta.content = locale
  for (const element of root.querySelectorAll<HTMLElement>('[data-reader-text]')) {
    element.textContent = text(element.dataset.readerText as PublicMessage)
  }
  for (const element of root.querySelectorAll<HTMLElement>('[data-reader-label]')) {
    element.setAttribute(element instanceof HTMLImageElement ? 'alt' : 'aria-label', text(element.dataset.readerLabel as PublicMessage))
  }
  const setLocale = readerPreferences(root, 'locale', value => {
    if (value !== 'en' && value !== 'zh-CN') return
    if (value === locale) return
    document.cookie = `fsus_locale=${value}; Path=/; Max-Age=31536000; SameSite=Lax${location.protocol === 'https:' ? '; Secure' : ''}`
    location.reload()
  }, signal)
  setLocale(locale)

  let mode = 'system'
  try { mode = localStorage.getItem(themeKey) ?? mode } catch { /* Storage can be disabled. */ }
  const setTheme = readerPreferences(root, 'theme', value => {
    theme(value)
    try { localStorage.setItem(themeKey, mode) } catch { /* Theme remains active for this page. */ }
  }, signal)
  function theme(value: string) {
    mode = value === 'light' || value === 'dark' ? value : 'system'
    const resolved = mode === 'system' ? (themeMedia.matches ? 'dark' : 'light') : mode
    html.dataset.themeMode = mode
    html.dataset.themeResolved = resolved
    html.dataset.fsusTheme = resolved
    html.style.colorScheme = resolved
    setTheme(mode)
    renderBrand()
  }
  themeMedia.addEventListener('change', () => theme(mode), { signal })
  window.addEventListener('storage', event => { if (event.key === themeKey) theme(event.newValue ?? 'system') }, { signal })

  const disclosure = (name: string) => ({
    button: root.querySelector<HTMLButtonElement>(`button[aria-controls="${name}"]`)!,
    panel: root.querySelector<HTMLElement>(`#${name}`)!,
  })
  const search = disclosure('public-header-search')
  const menu = disclosure('public-header-menu')
  function show(target: ReturnType<typeof disclosure>, visible: boolean) {
    target.panel.hidden = !visible
    target.button.setAttribute('aria-expanded', String(visible))
  }
  search.button.addEventListener('click', () => {
    show(menu, false)
    show(search, Boolean(search.panel.hidden))
    if (!search.panel.hidden) search.panel.querySelector('input')?.focus()
  }, { signal })
  menu.button.addEventListener('click', () => {
    show(search, false)
    show(menu, Boolean(menu.panel.hidden))
  }, { signal })
  function close(target: ReturnType<typeof disclosure>) {
    show(target, false)
    target.button.focus()
  }
  root.querySelector('[data-reader-close-search]')?.addEventListener('click', () => close(search), { signal })
  root.querySelector('header')?.addEventListener('keydown', event => {
    if (event.key !== 'Escape') return
    if (!search.panel.hidden) close(search)
    else if (!menu.panel.hidden) close(menu)
  }, { signal })

  const siteTitle = meta('fsus-site-title') || "Fsu's Blog"
  const siteAuthor = meta('author') || ''
  const titleNodes = root.querySelectorAll<HTMLElement>('[data-reader-site-title]')
  const copyright = root.querySelector<HTMLElement>('[data-reader-copyright]')!
  const brandMark = root.querySelector<HTMLElement>('.site-brand-mark')!
  let seo: Awaited<ReturnType<typeof getSiteSeo>> | undefined
  for (const element of titleNodes) element.textContent = siteTitle
  function renderBrand() {
    for (const image of brandMark.querySelectorAll('img')) image.remove()
    const logo = safeBrandAssetUrl((html.dataset.fsusTheme === 'dark' ? seo?.siteLogoDarkUrl || seo?.siteLogoUrl : seo?.siteLogoUrl) ?? '')
    const wordmark = safeBrandAssetUrl(seo?.siteWordmarkUrl ?? '')
    for (const [kind, src] of [['logo', logo], ['wordmark', wordmark]] as const) {
      if (!src) continue
      const image = document.createElement('img')
      image.className = `site-brand-${kind}`
      image.alt = kind === 'wordmark' ? siteTitle : ''
      image.decoding = 'async'
      image.referrerPolicy = 'no-referrer'
      image.addEventListener('error', () => {
        image.remove()
        if (kind === 'wordmark') titleNodes[0].hidden = false
      }, { once: true })
      image.src = src
      brandMark.insertBefore(image, titleNodes[0])
    }
    titleNodes[0].hidden = Boolean(wordmark)
  }

  const year = new Date().getFullYear()
  function setLegal(legal?: Awaited<ReturnType<typeof getSiteCompliance>>) {
    const value = legal?.enabled ? legal : undefined
    const start = value?.copyrightStartYear
    copyright.textContent = ['©', start && start < year ? `${start}–${year}` : year,
      value?.copyrightOwner || seo?.author || siteAuthor, value?.copyrightText || text('nav.rightsReserved')].filter(Boolean).join(' ')
    const links = root.querySelector<HTMLElement>('[data-reader-compliance]')!
    links.replaceChildren()
    if (value) {
      function append(label: string, url?: string) {
        if (!label) return
        const element = url ? document.createElement('a') : document.createElement('span')
        if (url && element instanceof HTMLAnchorElement) element.href = url
        element.textContent = label
        links.append(element)
      }
      function https(raw: string) {
        const url = URL.parse(raw)
        return url?.protocol === 'https:' && !url.username && !url.password ? url.href : undefined
      }
      append(value.contentLicenseName, https(value.contentLicenseUrl))
      if (value.regionMode === 'mainland-cn') {
        const icp = https(value.icpRecordUrl), police = https(value.policeRecordUrl)
        if (icp) append(value.icpRecordNumber, icp)
        if (police) append(value.policeRecordNumber, police)
      }
      append(value.operatorName)
      if (/^[A-Za-z0-9._+@-]+$/.test(value.contactEmail)) append(value.contactEmail, `mailto:${value.contactEmail}`)
    }
    links.hidden = links.children.length === 0
  }
  theme(mode)
  setLegal()
  const chromeReady = Promise.all([getSiteSeo(signal).catch(() => undefined), getSiteCompliance(signal).catch(() => undefined)])
    .then(([brand, legal]) => {
      if (signal.aborted) return
      seo = brand
      renderBrand()
      setLegal(legal)
    })

  const { id, publication } = coordinate
  const session = refreshSiteAuthority(() => !signal.aborted, signal).catch(() => null)
  void session.then(current => {
    if (signal.aborted) return
    for (const element of root.querySelectorAll<HTMLElement>('[data-reader-admin]')) element.hidden = !current?.canAuthor
    for (const element of root.querySelectorAll<HTMLElement>('[data-reader-account]')) element.hidden = !current
    for (const element of root.querySelectorAll<HTMLElement>('[data-reader-guest]')) element.hidden = Boolean(current)
  })
  const section = root.querySelector<HTMLElement>('[data-reader-comments]')!
  section.querySelector<HTMLAnchorElement>('[data-comment-sign-in] a')!.href =
    '/login?' + new URLSearchParams({ redirect: location.pathname + '#article-comments-title' })
  let canWarm = () => false
  const comments = startReaderComments({ coordinate, section, locale, session, canWarm: () => canWarm(), signal })

  const date = root.querySelector<HTMLTimeElement>('[data-article-taxonomy] time')!
  date.dateTime = date.textContent?.trim() ?? ''
  const article = readPublicArticle(id, signal)
  const gallery = root.querySelector<HTMLElement>('[data-article-images]')!
  const imageError = root.querySelector<HTMLElement>('[data-article-image-error]')!
  let loadingMedia = false
  async function images() {
    if (loadingMedia || signal.aborted) return
    loadingMedia = true
    imageError.hidden = true
    try {
      const current = await article
      if (current.publication !== publication || !current.hasPublishedMedia) return
      const values = await fetchPublicArticleMedia(id, publication, signal)
      if (signal.aborted) return
      gallery.replaceChildren()
      for (const [index, image] of values.filter(image => image.url !== current.coverImageUrl).entries()) {
        const element = document.createElement('img')
        element.addEventListener('error', () => {
          element.remove()
          gallery.hidden = gallery.children.length === 0
          imageError.hidden = false
        }, { once: true, signal })
        element.alt = text('reading.imageNumber', { index: index + 1 })
        element.width = image.width
        element.height = image.height
        element.loading = 'lazy'
        element.decoding = 'async'
        element.src = image.url
        gallery.append(element)
      }
      gallery.hidden = gallery.children.length === 0
    } catch {
      if (!signal.aborted) imageError.hidden = false
    } finally {
      loadingMedia = false
    }
  }
  root.querySelector('[data-article-reload-images]')?.addEventListener('click', () => void images(), { signal })
  const articleReady = article.then(value => {
    if (signal.aborted || value.id !== id || value.publication !== publication) return
    if (managedArticleCoverDigest(value)) {
      const cover = root.querySelector<HTMLImageElement>('[data-article-cover]')!
      cover.src = value.coverImageUrl
      cover.hidden = false
    }
    const taxonomy = root.querySelector<HTMLElement>('[data-article-taxonomy]')!
    taxonomy.querySelectorAll('a').forEach(link => link.remove())
    function addTaxonomy(path: string, label: string) {
      const link = document.createElement('a')
      link.href = path
      link.textContent = label
      taxonomy.append(link)
    }
    if (value.category.id > 0) addTaxonomy(`/category/${value.category.id}`, value.category.name)
    for (const tag of value.tags) addTaxonomy(`/tag/${tag.id}`, '#' + tag.name)
    if (value.hasPublishedMedia) void images()
  }).catch(() => undefined)

  const neighbors = root.querySelector<HTMLElement>('[data-article-neighbors]')!
  const neighborsReady = publicRelatedReading(id, publication, signal).then(value => {
    if (signal.aborted) return
    for (const side of ['previous', 'next'] as const) {
      const target = value[side]
      const link = neighbors.querySelector<HTMLAnchorElement>(`[data-related-role="${side}"]`)!
      link.hidden = !target
      if (!target) continue
      link.href = `/article/${target.id}`
      link.setAttribute('aria-label', `${text(side === 'previous' ? 'reading.previousArticle' : 'reading.nextArticle')} · ${target.title}`)
    }
    neighbors.hidden = !value.previous && !value.next
  }).catch(() => undefined)

  canWarm = observeReaderReadiness({
    root,
    body: root.querySelector<HTMLElement>('[data-fsus-article-read-body]')!,
    initial: Promise.all([articleReady, chromeReady, neighborsReady, comments.initial]),
    commentsSettled: comments.settled,
    navigationOpen: () => !search.panel.hidden || !menu.panel.hidden,
    prewarmEnabled: root.querySelector('[data-fsus-editor-prewarm]')?.textContent === '1',
    warm: () => comments.warmEditor('idle'),
    signal,
  })
}

if (root) {
  const key = root.querySelector('[data-fsus-article-coordinate]')?.textContent?.trim()
  const match = /^([1-9][0-9]*):([1-9][0-9]*):([1-9][0-9]*)$/.exec(key ?? '')
  if (match) {
    const coordinate = { id: Number(match[1]), publication: BigInt(match[2]) }
    const readingBody = root.querySelector<HTMLElement>('[data-fsus-article-read-body]')!
    observeVisibleArticleRead(readingBody, coordinate)
    let controller = new AbortController()
    setupReader(root, coordinate, controller.signal)
    window.addEventListener('pagehide', () => controller.abort())
    window.addEventListener('pageshow', event => {
      if (!event.persisted) return
      controller = new AbortController()
      setupReader(root, coordinate, controller.signal)
    })
  }
}
