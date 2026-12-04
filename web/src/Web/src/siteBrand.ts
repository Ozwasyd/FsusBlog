import { computed, ref } from 'vue'
import type { SiteSeo } from '../../Contracts/site-config.ts'
import { safeBrandAssetUrl } from './brandAssetUrl'
export { safeBrandAssetUrl } from './brandAssetUrl'

export interface SiteBrandState {
  title: string
  author: string
  siteLogoUrl: string
  siteLogoDarkUrl: string
  siteWordmarkUrl: string
}

const initialTitle = document.head.querySelector<HTMLMetaElement>('meta[name="fsus-site-title"]')?.content || "Fsu's Blog"
const initialAuthor = document.head.querySelector<HTMLMetaElement>('meta[name="author"]')?.content || ''

export const siteBrand = ref<SiteBrandState>({
  title: initialTitle,
  author: initialAuthor,
  siteLogoUrl: '',
  siteLogoDarkUrl: '',
  siteWordmarkUrl: '',
})

export const siteTitle = computed(() => siteBrand.value.title)
export const siteConfigEpoch = ref(0)

export function applySiteBrand(seo: Pick<SiteSeo, 'title' | 'author' | 'siteLogoUrl' | 'siteLogoDarkUrl' | 'siteWordmarkUrl'>): void {
  const title = seo.title.trim() || initialTitle
  siteBrand.value = {
    title,
    author: seo.author.trim(),
    siteLogoUrl: safeBrandAssetUrl(seo.siteLogoUrl),
    siteLogoDarkUrl: safeBrandAssetUrl(seo.siteLogoDarkUrl),
    siteWordmarkUrl: safeBrandAssetUrl(seo.siteWordmarkUrl),
  }
  const meta = document.head.querySelector<HTMLMetaElement>('meta[name="fsus-site-title"]')
  if (meta) meta.content = title
}

export function bumpSiteConfigEpoch(): void {
  siteConfigEpoch.value += 1
}
