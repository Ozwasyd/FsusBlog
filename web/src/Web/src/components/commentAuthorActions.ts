import { computed, onBeforeUnmount, shallowRef, watch, type ComputedRef, type InjectionKey, type Ref } from 'vue'
import { commentAuthorEligibility } from '../../../Contracts/comment-author'
import { commentReportingAvailable } from '../../../Contracts/comment-reports'
import type { CommentNode } from '../../../Contracts/comment-read'
import { WireLimits } from '../../../Contracts/wire.generated'
import { currentSession, identityEpoch } from '../session'

export const commentAuthorDelete: InjectionKey<(id: string) => void> = Symbol('comment author delete')
export const commentAuthorEdit: InjectionKey<(node: CommentNode) => void> = Symbol('comment author edit')
export const commentReport: InjectionKey<{
  available: Readonly<Ref<boolean>>
  start: (node: CommentNode) => void
}> = Symbol('comment report')
export const commentReply: InjectionKey<{
  available: Readonly<Ref<boolean>>
  start: (node: CommentNode) => void
}> = Symbol('comment reply')

function editDeadline(node: CommentNode) {
  return node.createdAt + WireLimits.CommentAuthorEditWindowMinutes * 60_000
}

export function canOpenCommentEditor(node: CommentNode, now = Date.now()) {
  return node.author.mode === 'public' && !node.deleted && now < editDeadline(node)
}

export function useCommentReportingAvailability() {
  const available = shallowRef(false)
  watch([identityEpoch, () => currentSession.value?.siteSessionId], async ([epoch, handle], _, cleanup) => {
    available.value = false
    const session = currentSession.value
    if (!handle || !session || session.expiresAt <= Date.now()) return
    const controller = new AbortController()
    cleanup(() => controller.abort())
    try {
      await commentReportingAvailable(handle, controller.signal)
      if (!controller.signal.aborted && identityEpoch.value === epoch && currentSession.value?.siteSessionId === handle)
        available.value = true
    } catch {
      // Report availability is optional on an older catalog.
    }
  }, { immediate: true, flush: 'sync' })
  return available
}

export function useCommentAuthorEligibility(article: () => number, nodes: ComputedRef<readonly CommentNode[]>) {
  const allowed = shallowRef({ deletable: new Set<string>(), editable: new Set<string>() })
  const candidates = computed(() => [...new Set(nodes.value.filter(node => node.author.mode === 'public' && !node.deleted)
    .map(node => node.id))].join(','))
  let request: AbortController | undefined
  // Incremental eligibility cache keyed by (articleId, identityEpoch, siteSessionId) so expanding
  // a reply thread only queries newly revealed comment IDs instead of re-checking all loaded comments!
  let cacheKey = ''
  let checkedIds = new Set<string>()
  let cachedDeletable = new Set<string>()
  let cachedEditable = new Set<string>()
  onBeforeUnmount(() => request?.abort())
  watch([article, candidates, identityEpoch, () => currentSession.value?.siteSessionId], async ([id, keys, epoch, handle], _, cleanup) => {
    const nextCacheKey = `${id}:${epoch}:${handle ?? ''}`
    if (nextCacheKey !== cacheKey) {
      cacheKey = nextCacheKey
      checkedIds = new Set()
      cachedDeletable = new Set()
      cachedEditable = new Set()
      allowed.value = { deletable: new Set(), editable: new Set() }
    }
    const session = currentSession.value
    if (!keys || !handle || !session || session.expiresAt <= Date.now()) {
      allowed.value = { deletable: new Set(), editable: new Set() }
      return
    }
    const controller = new AbortController()
    request = controller
    let expiry: ReturnType<typeof setTimeout> | undefined
    cleanup(() => {
      controller.abort()
      clearTimeout(expiry)
    })
    const ids = keys.split(',')
    const missing = ids.filter(cid => !checkedIds.has(cid))
    try {
      if (missing.length > 0) {
        const chunks: string[][] = []
        for (let index = 0; index < missing.length; index += WireLimits.CommentAuthorBatchSize) {
          chunks.push(missing.slice(index, index + WireLimits.CommentAuthorBatchSize))
        }
        const pages = await Promise.all(
          chunks.map(chunk => commentAuthorEligibility(id, chunk, handle, controller.signal)),
        )
        if (controller.signal.aborted || cacheKey !== nextCacheKey) return
        for (let i = 0; i < chunks.length; i++) {
          for (const cid of chunks[i]) checkedIds.add(cid)
          const page = pages[i]
          for (const eligible of page.ids) {
            cachedDeletable.add(eligible)
            if (page.editEnabled) cachedEditable.add(eligible)
          }
        }
      }
      const idSet = new Set(ids)
      const deletable = new Set<string>()
      for (const cid of cachedDeletable) if (idSet.has(cid)) deletable.add(cid)
      const editCandidates = nodes.value.filter(node => cachedEditable.has(node.id))
      const update = () => {
        if (controller.signal.aborted || identityEpoch.value !== epoch || handle !== currentSession.value?.siteSessionId) return
        const now = Date.now()
        const editable = new Set<string>()
        let nextExpiry = Infinity
        for (const node of editCandidates) {
          if (!canOpenCommentEditor(node, now)) continue
          editable.add(node.id)
          nextExpiry = Math.min(nextExpiry, editDeadline(node))
        }
        allowed.value = { deletable, editable }
        if (Number.isFinite(nextExpiry)) expiry = setTimeout(update, Math.min(nextExpiry - now, 2_147_483_647))
      }
      update()
    } catch {
      // Signed-out, ineligible and unavailable all leave the public reading surface unchanged.
    }
  }, { immediate: true, flush: 'sync' })
  return allowed
}
