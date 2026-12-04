import { watch, type Ref } from 'vue'
import { observeVisibleArticleRead, type ArticleCoordinate } from './visible-article-read'

export function useArticleReadProof(body: Readonly<Ref<HTMLElement | null>>, article: () => ArticleCoordinate | undefined) {
  if (typeof document === 'undefined') return

  let activeArticle: ArticleCoordinate | undefined
  let challengeRequested = false

  watch([body, article], ([element, coordinate], _, onCleanup) => {
    if (!element || !coordinate || coordinate.id <= 0 || coordinate.publication <= 0n) return
    if (!activeArticle || activeArticle.id !== coordinate.id || activeArticle.publication !== coordinate.publication) {
      activeArticle = coordinate
      challengeRequested = false
    }
    if (challengeRequested) return
    const stop = observeVisibleArticleRead(element, coordinate, () => body.value === element && article() === coordinate, () => {
      if (challengeRequested) return false
      challengeRequested = true
      return true
    })
    if (stop) onCleanup(stop)
  }, { flush: 'post' })
}
