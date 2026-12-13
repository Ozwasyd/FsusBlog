<script lang="ts">
import { resolveMarkdownAsset } from '@ozwasyd/fsusui/wasm'

const markdownSimd128Probe = new Uint8Array([
  0, 97, 115, 109, 1, 0, 0, 0, 1, 5, 1, 96, 0, 1, 123, 3, 2, 1, 0,
  10, 10, 1, 8, 0, 65, 0, 253, 15, 253, 98, 11,
])
let markdownWasmPreloadStarted = false

function preloadArticleMarkdownWasm() {
  if (markdownWasmPreloadStarted || typeof globalThis.WebAssembly?.validate !== 'function') return
  // WebKit can fetch the full Wasm file again when the runtime consumes it.
  if (navigator.vendor === 'Apple Computer, Inc.') return
  const link = document.createElement('link')
  if (!link.relList?.supports?.('preload')) return
  try {
    const kind = WebAssembly.validate(markdownSimd128Probe) ? 'simd' : 'basic'
    const asset = new URL(resolveMarkdownAsset(kind).wasmUrl, location.href)
    if (asset.origin !== location.origin || (asset.protocol !== 'http:' && asset.protocol !== 'https:') ||
        asset.username || asset.password) return
    markdownWasmPreloadStarted = true
    if (performance.getEntriesByName(asset.href, 'resource').length) return

    link.rel = 'preload'
    link.as = 'fetch'
    link.type = 'application/wasm'
    link.crossOrigin = 'anonymous'
    link.href = asset.href
    document.head.append(link)
  } catch {
    // FsusUI still loads the runtime when rendering begins.
  }
}
</script>

<script setup lang="ts">
import { t } from '../siteLocale'
import { siteTitle } from '../siteBrand'
import { computed, nextTick, ref, shallowRef, watch } from 'vue'
import { RouterLink, useRoute, useRouter } from 'vue-router'
import { FsusAlert, FsusButton } from '@ozwasyd/fsusui'
import '@ozwasyd/fsusui/styles/markdown.css'
import { FsusMarkdownRenderer } from '@ozwasyd/fsusui/markdown'
import { api, ApiError, ProtocolError } from '../../contracts/client'
import { managedArticleCoverDigest, type PublicArticleImage } from '../../contracts/published-media'
import { useArticleReadProof } from '../article-read-proof'
import { formatLocalIsoDate, toUtcIsoString } from '../dateFormatCache'
import { loadArticleMedia, readInitialArticle, visibleReadingBlock } from '../publicEntry'
import ArticleBackdrop from '../components/ArticleBackdrop.vue'
import ArticleComments from '../components/ArticleComments.vue'
import ArticleMarkdownScope from '../components/ArticleMarkdownScope.vue'
import ArticleNeighbors from '../components/ArticleNeighbors.vue'

const route = useRoute()
const router = useRouter()
const article = shallowRef<Awaited<ReturnType<typeof api.publicArticle>>>()
const readBody = ref<HTMLElement | null>(null)
const serverBodyHost = ref<HTMLElement | null>(null)
const serverReading = shallowRef<NonNullable<ReturnType<typeof readInitialArticle>>['serverReading']>()
const markdown = ref<InstanceType<typeof FsusMarkdownRenderer>>()
const renderedArticle = shallowRef<typeof article.value>()
const images = shallowRef<readonly PublicArticleImage[]>()
const failedImages = shallowRef<ReadonlySet<string>>(new Set())
const imageLoadFailed = ref(false)
const error = ref('')
const cover = computed(() => {
  const value = article.value
  return value && managedArticleCoverDigest(value) ? value.coverImageUrl : undefined
})
const galleryImages = computed(() => images.value?.filter(image => image.url !== cover.value))
const busy = ref(true)
const retry = ref(0)
const nativeMarkdown = import.meta.env.FSUS_MARKDOWN_NATIVE
const date = (value: number) => formatLocalIsoDate(value)
const dateIso = (value: number) => toUtcIsoString(value)

function matchingLinks(root: HTMLElement | null, source: HTMLAnchorElement): HTMLAnchorElement[] {
  return [...(root?.querySelectorAll<HTMLAnchorElement>('a[href]') ?? [])]
    .filter(link => link.href === source.href && link.textContent?.trim() === source.textContent?.trim())
}

let replacementReady = false
async function releaseServerBody() {
  const server = serverReading.value
  if (!server || !replacementReady) return
  const selected = document.getSelection()
  if (selected?.rangeCount && !selected.isCollapsed && selected.getRangeAt(0).intersectsNode(server.body)) return

  const current = article.value
  const richBody = readBody.value?.querySelector<HTMLElement>('.article-markdown-staged') ?? null
  const block = window.scrollY > 0 ? visibleReadingBlock(server.body) : undefined
  let nextBlock: HTMLElement | undefined
  let top = 0
  if (block) {
    // A virtualized renderer may not have mounted the reader's paragraph yet.
    if (block === server.body) return
    const text = block.textContent?.trim()
    if (!text) return
    const matches = (node: Element) => (!block.id || node.id === block.id) && node.textContent?.trim() === text
    const candidates = Array.from(richBody?.getElementsByTagName(block.localName) ?? []).filter(matches)
    if (candidates.length !== 1 || !(candidates[0] instanceof HTMLElement)) return
    if (!block.id && Array.from(server.body.getElementsByTagName(block.localName)).some(node => node !== block && matches(node))) return
    nextBlock = candidates[0]
    top = block.getBoundingClientRect().top
  }

  const active = document.activeElement
  const link = active instanceof HTMLAnchorElement && server.body.contains(active) ? active : undefined
  const nextLink = link ? matchingLinks(richBody, link)[matchingLinks(server.body, link).indexOf(link)] : undefined
  if (link && !nextLink) return
  serverReading.value = undefined
  if (!link && !nextBlock) return
  await nextTick()
  if (article.value !== current) return
  if (nextBlock?.isConnected)
    window.scrollBy({ top: nextBlock.getBoundingClientRect().top - top, behavior: 'instant' })
  if (nextLink?.isConnected && document.activeElement === document.body)
    nextLink.focus({ preventScroll: true })
}

async function rendererReady() {
  replacementReady = true
  await nextTick()
  void releaseServerBody()
}

watch(serverBodyHost, (host, _, cleanup) => {
  const server = serverReading.value
  if (!host || !server) return
  server.body.removeAttribute('data-fsus-article-read-body')
  server.body.classList.remove('blog-markdown', 'blog-markdown--article')
  server.body.dataset.fsusServerReading = ''
  host.appendChild(server.body)
  if (server.focused && document.activeElement === document.body) {
    const target = host.contains(server.focused) ? server.focused : host.closest<HTMLElement>('#page-content')
    target?.focus({ preventScroll: true })
  }
  if (server.selected) document.getSelection()?.setBaseAndExtent(...server.selected)
  if (server.scrolled) {
    window.scrollBy({ top: server.scrolled.element.getBoundingClientRect().top - server.scrolled.top, behavior: 'instant' })
  } else if (route.hash && !server.selected) {
    const target = document.getElementById(route.hash.slice(1))
    if (target && server.body.contains(target)) target.scrollIntoView({ behavior: 'instant' })
  }

  let frame = 0
  const retryWhenReadingChanges = () => {
    if (!replacementReady || frame) return
    frame = requestAnimationFrame(() => { frame = 0; void releaseServerBody() })
  }
  const viewportScrolled = () => {
    // The renderer watches the scrolling element; viewport scroll events target the document.
    document.scrollingElement?.dispatchEvent(new Event('scroll'))
    retryWhenReadingChanges()
  }
  host.addEventListener('focusout', retryWhenReadingChanges)
  document.addEventListener('selectionchange', retryWhenReadingChanges)
  document.addEventListener('scroll', viewportScrolled, { passive: true })
  cleanup(() => {
    cancelAnimationFrame(frame)
    host.removeEventListener('focusout', retryWhenReadingChanges)
    document.removeEventListener('selectionchange', retryWhenReadingChanges)
    document.removeEventListener('scroll', viewportScrolled)
  })
}, { flush: 'post' })

useArticleReadProof(readBody, () => {
  const current = article.value
  return current?.id === Number(route.params.id) && (!nativeMarkdown || renderedArticle.value === current) ? current : undefined
})

watch([() => route.hash, renderedArticle, markdown, serverReading], ([hash, rendered, renderer, retained], _, cleanup) => {
  if (retained || !renderer || !rendered || rendered !== article.value || rendered.id !== Number(route.params.id) ||
      !hash || hash === '#page-content' || hash === '#article-comments-title' || /^#comment-[1-9][0-9]{0,18}$/.test(hash)) return

  // Let route scrolling settle before revealing the block from the rendered article.
  const frame = requestAnimationFrame(() => { void renderer.revealFragment(hash, { behavior: 'instant' }) })
  cleanup(() => {
    cancelAnimationFrame(frame)
    // A later reveal cancels work for an unmounted chunk, even when the new target is empty.
    void renderer.revealFragment('')
  })
}, { flush: 'post' })

function imageUnavailable(image: PublicArticleImage) {
  if (images.value?.includes(image)) failedImages.value = new Set([...failedImages.value, image.digest])
}

watch([() => route.params.id, retry], async ([id], _, cleanup) => {
  const request = new AbortController()
  cleanup(() => request.abort())
  article.value = undefined
  renderedArticle.value = undefined
  replacementReady = false
  serverReading.value = undefined
  images.value = undefined
  failedImages.value = new Set()
  imageLoadFailed.value = false
  busy.value = true
  error.value = ''
  const articleId = Number(id)
  const current = () => !request.signal.aborted && route.params.id === id
  const initial = readInitialArticle(router.currentRoute.value, request.signal)
  let value: Awaited<ReturnType<typeof api.publicArticle>>
  let prefetchedMedia: Promise<readonly PublicArticleImage[]> | undefined
  try {
    const prefetched = initial && await initial.value
    value = prefetched?.detail ?? await api.publicArticle(articleId, request.signal)
    if (!current()) return
    if (value.id !== articleId) throw new ProtocolError('Unexpected article coordinates.')
    prefetchedMedia = prefetched?.images
    if (nativeMarkdown) {
      serverReading.value = initial?.serverReading
      if (!serverReading.value) preloadArticleMarkdownWasm()
    }
    article.value = value
    document.title = `${value.title} · ${siteTitle.value}`
  } catch (cause) {
    if (current()) error.value = cause instanceof ApiError && cause.status === 404 ? 'missing' : 'failed'
    return
  } finally {
    if (current()) busy.value = false
  }

  if (!value.hasPublishedMedia) return
  try {
    const loaded = await (prefetchedMedia ?? loadArticleMedia(value, request.signal))
    if (current()) images.value = loaded
  } catch {
    if (current()) imageLoadFailed.value = true
  }
}, { immediate: true })
</script>

<template>
  <section v-if="busy" class="reading-column editorial-page">
    <p role="status">{{ t('reading.loadingArticle') }}</p>
  </section>
  <section v-else-if="error" class="reading-column editorial-page">
    <h1>{{ t(error === 'missing' ? 'reading.articleMissing' : 'reading.articleFailed') }}</h1>
    <p v-if="error === 'missing'">{{ t('reading.withdrawn') }}</p>
    <FsusButton v-if="error === 'failed'" @click="retry++">{{ t('reading.retry') }}</FsusButton>
    <RouterLink v-else to="/">{{ t('reading.returnHome') }}</RouterLink>
  </section>
  <article v-else-if="article" class="reading-column editorial-page article-body" v-bind="{ 'data-fsus-surface': 'reading' }">
    <img v-if="cover" :src="cover" :alt="t('reading.cover')" class="article-cover">
    <div class="article-header-band" v-bind="{ 'data-has-cover': cover ? '1' : '0' }">
      <ArticleBackdrop v-if="article.backdropPack" :pack="article.backdropPack" :has-cover="Boolean(cover)" />
      <header class="editorial-rule">
        <h1>{{ article.title }}</h1>
        <div class="article-taxonomy metadata">
          <span v-if="article.publishedAt">{{ t('reading.published') }} <time :datetime="dateIso(article.publishedAt)">{{ date(article.publishedAt) }}</time></span>
          <RouterLink v-if="article.category.id > 0" :to="{ name: 'category', params: { id: article.category.id } }">{{ article.category.name }}</RouterLink>
          <RouterLink v-for="tag in article.tags" :key="tag.id" :to="{ name: 'tag', params: { id: tag.id } }">#{{ tag.name }}</RouterLink>
        </div>
      </header>
    </div>
    <FsusAlert v-if="!nativeMarkdown" :title="t('reading.formatUnavailable')" tone="info" :closable="false" :show-icon="false" />
    <div ref="readBody" class="blog-markdown blog-markdown--article" :class="{ 'article-markdown-handoff': serverReading }"
      v-bind="{ 'data-fsus-article-read-body': '' }">
      <div v-if="serverReading" ref="serverBodyHost" />
      <ArticleMarkdownScope v-if="nativeMarkdown">
        <FsusMarkdownRenderer ref="markdown" :key="`${article.id}:${article.publication}`" :content="article.body"
          :content-version="article.publication.toString()" mode="article" :class="{ 'article-markdown-staged': serverReading }"
          :inert="serverReading ? true : undefined" :aria-hidden="serverReading ? true : undefined"
          @placeholders-ready="rendererReady" @render-complete="renderedArticle = article; rendererReady()" />
      </ArticleMarkdownScope>
      <pre v-else class="article-source">{{ article.body }}</pre>
    </div>
    <section v-if="galleryImages?.length && failedImages.size < galleryImages.length" :aria-label="t('reading.images')"
      v-bind="{ 'data-fsus-public-article-media': '', 'data-article-id': article.id, 'data-publication': article.publication.toString() }">
      <template v-for="(image, index) in galleryImages" :key="image.digest">
        <img v-if="!failedImages.has(image.digest)" :src="image.url" :width="image.width" :height="image.height"
          :alt="t('reading.imageNumber', { index: index + 1 })" loading="lazy" decoding="async" @error="imageUnavailable(image)">
      </template>
    </section>
    <div v-if="imageLoadFailed || failedImages.size" class="article-image-error">
      <p>{{ t('reading.imagesFailed') }}</p>
      <FsusButton @click="retry++">{{ t('reading.reloadImages') }}</FsusButton>
    </div>
    <ArticleNeighbors :article-id="article.id" :publication="article.publication" />
    <ArticleComments :key="article.id" :article-id="article.id" :publication="article.publication" />
  </article>
</template>

<style scoped>
.article-markdown-handoff { position: relative; }
.article-markdown-staged { position: absolute; inset: 0 0 auto; opacity: 0; }
.article-image-error { margin-block: 2rem; }
</style>
