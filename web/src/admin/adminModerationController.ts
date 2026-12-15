import { ApiError } from '../../contracts/aeds.ts'
import { readAdminCommentQueue, type AdminCommentCursor, type AdminCommentQueue } from '../../contracts/admin-identity.ts'
import {
  claimComment, decideComment, releaseCommentClaim, validModerationReason,
  type AdminModerationClaim, type AdminModerationDecision,
} from '../../contracts/admin-moderation.ts'
import {
  claimModerationBatch, proveAndDecideModerationBatch, readModerationBatchConflicts,
  type AdminModerationBatchDecision,
} from '../../contracts/admin-moderation-batch.ts'
import { proveAdminModerationDecision } from '../../contracts/admin-step-up.ts'
import {
  readCommentRevisions, readModerationTimeline, validModerationCoordinates,
  type CommentRevisionPage, type ModerationTimeline,
} from '../../contracts/comment-moderation-timeline.ts'
import { WireLimits } from '../../contracts/wire-constants.generated.ts'
import type { MessageKey } from '../siteLocale.ts'
import {
  AdminOperationChannel, AdminSessionScope,
  type AdminOperationContext,
} from './adminOperationCoordinator.ts'

export type ModerationConflictMessage = Readonly<{ key: MessageKey; conflicts: readonly AdminCommentCursor[] }>
export type ModerationDisplayMessage =
  | MessageKey | Readonly<{ key: MessageKey; params: Readonly<Record<string, string | number>> }> | ModerationConflictMessage

export const defaultAdminModerationTransport = {
  readAdminCommentQueue, claimComment, releaseCommentClaim, proveAdminModerationDecision,
  decideComment, claimModerationBatch, proveAndDecideModerationBatch, readModerationTimeline, readCommentRevisions,
}
export type AdminModerationTransport = typeof defaultAdminModerationTransport
export interface AdminModerationHooks {
  onSessionLost?: (error: ApiError) => void
}
export interface AdminModerationControllerOptions {
  transport?: AdminModerationTransport; hooks?: AdminModerationHooks
}
export type AdminModerationState = Readonly<{
  queue: AdminCommentQueue | null
  selected: ReadonlySet<string>
  activeKey: string | null
  activeDecision: 1 | 2 | null
  busy: boolean
  failure: ModerationDisplayMessage | ''
  notice: ModerationDisplayMessage | ''
  historyArticle: string
  historyComment: string
  historyDialogOpen: boolean
  historyLoading: boolean
  historyError: MessageKey | ''
  history: ModerationTimeline | null
  revisions: CommentRevisionPage | null
}>

export function moderationCoordinate(row: AdminCommentCursor): string { return `${row.articleId}/${row.commentId}` }
function repeatableConflict(error: unknown): boolean { return error instanceof ApiError && (error.status === 404 || error.status === 409) }
function isPasskeyAbort(error: unknown): boolean {
  return error instanceof DOMException && (error.name === 'AbortError' || error.name === 'NotAllowedError')
}
function batchConflict(error: unknown, targets: readonly AdminCommentCursor[]): ModerationConflictMessage | null {
  const conflicts = readModerationBatchConflicts(error, targets)
  return conflicts ? { key: 'admin.moderation.m63', conflicts } : null
}

type ModerationData = Omit<AdminModerationState, 'busy' | 'historyLoading'>
type WritableModerationData = { -readonly [K in keyof ModerationData]: ModerationData[K] }

const emptyModerationData = (): WritableModerationData => ({
  queue: null, selected: new Set(), activeKey: null, activeDecision: null,
  failure: '', notice: '', historyArticle: '', historyComment: '', historyDialogOpen: false,
  historyError: '', history: null, revisions: null,
})

/**
 * Streamlined state controller for AdminModerationControls.
 * Automates short-lived claim locks around Passkey Step-Up and decision submission,
 * automatically releasing locks on cancellation/failure and updating the queue in place.
 */
export class AdminModerationController {
  private readonly transport: AdminModerationTransport
  private readonly hooks: AdminModerationHooks
  private readonly scope: AdminSessionScope
  private readonly mainChannel: AdminOperationChannel
  private readonly historyChannel: AdminOperationChannel
  private readonly listeners = new Set<() => void>()

  private s: WritableModerationData = emptyModerationData()
  private cursor: AdminCommentCursor | null = null
  private _snapshot: AdminModerationState

  constructor(options: AdminModerationControllerOptions = {}) {
    this.transport = options.transport ?? defaultAdminModerationTransport
    this.hooks = options.hooks ?? {}
    this.scope = new AdminSessionScope({
      onReset: () => {
        this.clearReviewInternal()
        this.emitChange()
      },
    })
    this.mainChannel = new AdminOperationChannel(this.scope, () => this.emitChange())
    this.historyChannel = new AdminOperationChannel(this.scope, () => this.emitChange())
    this._snapshot = this.buildSnapshot()
  }

  get state(): AdminModerationState { return this._snapshot }
  get disposed(): boolean { return this.scope.disposed }
  get selectedTargets() {
    return this.s.queue?.comments.filter(row => this.s.selected.has(moderationCoordinate(row))) ?? []
  }
  get selectableLimit(): number {
    return Math.min(this.s.queue?.comments.length ?? 0, WireLimits.AdminModerationBatchCount)
  }
  get allSelectableSelected(): boolean {
    const limit = this.selectableLimit
    return limit > 0 && this.s.selected.size >= limit
  }
  get batchSelectionEnabled(): boolean {
    return this.s.queue?.batchEnabled === true && this.s.queue.comments.length > 0
  }
  get canReadHistory(): boolean {
    return !this.historyChannel.pending && validModerationCoordinates(this.s.historyArticle, this.s.historyComment)
  }

  snapshot(): AdminModerationState { return this._snapshot }
  subscribe(listener: () => void): () => void {
    this.listeners.add(listener)
    return () => this.listeners.delete(listener)
  }

  bindSession(signal: AbortSignal, options: Readonly<{ autoLoad?: boolean }> = {}): void {
    const { active } = this.scope.bindSession(signal)
    if (active && (options.autoLoad ?? true)) void this.load()
  }

  cancel(): void { this.scope.cancelOperations() }
  dispose(): void { this.scope.dispose() }

  private setHistoryKey(key: 'historyArticle' | 'historyComment', value: string): void {
    if (this.s[key] === value) return
    this.s[key] = value
    this.historyChannel.cancel()
    this.clearHistoryInternal()
    this.emitChange()
  }

  setHistoryArticle(value: string): void { this.setHistoryKey('historyArticle', value) }
  setHistoryComment(value: string): void { this.setHistoryKey('historyComment', value) }
  setHistoryDialogOpen(open: boolean): void {
    if (this.s.historyDialogOpen === open) return
    this.s.historyDialogOpen = open
    this.emitChange()
  }

  load(after: AdminCommentCursor | null = null): Promise<boolean> | undefined {
    return this.runMain(async ctx => {
      this.s.selected = new Set()
      if (!this.s.queue || after !== null) {
        this.s.queue = null
        this.emitChange()
      }
      const response = await this.transport.readAdminCommentQueue(after, ctx.signal)
      if (!ctx.isCurrent()) return
      this.cursor = after
      this.s.queue = response
      this.emitChange()
    }, () => 'admin.moderation.m12')
  }

  select(row: AdminCommentCursor, checked: boolean): void {
    if (!this.batchSelectionEnabled || this.mainChannel.pending || !this.scope.active) return
    const key = moderationCoordinate(row)
    const next = new Set(this.s.selected)
    if (!checked) next.delete(key)
    else if (next.size < WireLimits.AdminModerationBatchCount) next.add(key)
    this.s.selected = next
    this.emitChange()
  }

  toggleSelectAll(): void {
    if (!this.batchSelectionEnabled || this.mainChannel.pending || !this.scope.active || !this.s.queue) return
    if (this.allSelectableSelected) {
      this.s.selected = new Set()
    } else {
      const next = new Set<string>()
      for (const row of this.s.queue.comments.slice(0, WireLimits.AdminModerationBatchCount)) {
        next.add(moderationCoordinate(row))
      }
      this.s.selected = next
    }
    this.emitChange()
  }

  clearSelection(): void {
    if (this.s.selected.size === 0 || this.mainChannel.pending) return
    this.s.selected = new Set()
    this.emitChange()
  }

  reviewOne(target: AdminCommentCursor, decision: 1 | 2, rawReason: string, activeKeyOverride?: string): Promise<boolean> | undefined {
    const reason = rawReason.trim()
    if (!validModerationReason(reason) || this.mainChannel.pending) return undefined
    const key = activeKeyOverride ?? moderationCoordinate(target)
    return this.runMain(async ctx => {
      this.s.activeKey = key
      this.s.activeDecision = decision
      this.emitChange()

      let receipt: AdminModerationClaim | null = null
      let decided = false
      try {
        receipt = await this.transport.claimComment(target, ctx.signal)
        if (!ctx.isCurrent()) return
        const { expiresAt: _, ...rest } = receipt
        const command: AdminModerationDecision = { ...rest, expectedStatus: 0, decision, reason }
        const proof = await this.transport.proveAdminModerationDecision(command, ctx.signal)
        if (!ctx.isCurrent()) return
        await this.transport.decideComment(command, proof, ctx.signal)
        decided = true
        if (!ctx.isCurrent()) return
        this.removeItemsInPlace([target])
        await this.refreshQueueQuietly(ctx, decision === 1 ? 'admin.moderation.m23' : 'admin.moderation.m24')
      } catch (error) {
        if (receipt && !decided) {
          await this.releaseSingleClaimQuietly(receipt, ctx)
        }
        if (repeatableConflict(error) && ctx.isCurrent()) {
          await this.refreshQueueQuietly(ctx)
        }
        throw error
      } finally {
        this.s.activeKey = null
        this.s.activeDecision = null
        this.emitChange()
      }
    }, error => {
      if (isPasskeyAbort(error)) return 'admin.passkeyCanceled'
      if (repeatableConflict(error)) return 'admin.moderation.m17'
      return this.s.notice ? 'admin.moderation.m25' : 'admin.moderation.m26'
    })
  }

  reviewSelected(decision: 1 | 2, rawReason: string): Promise<boolean> | undefined {
    const targets = this.selectedTargets
    const reason = rawReason.trim()
    if (targets.length === 0 || !validModerationReason(reason) || this.mainChannel.pending) return undefined
    if (targets.length === 1) {
      return this.reviewOne(targets[0]!, decision, reason, 'batch')
    }

    return this.runMain(async ctx => {
      this.s.activeKey = 'batch'
      this.s.activeDecision = decision
      this.emitChange()

      let receipts: readonly AdminModerationClaim[] | null = null
      let decided = false
      try {
        receipts = await this.transport.claimModerationBatch(targets, ctx.signal)
        if (!ctx.isCurrent()) return
        const rows = receipts.map(({ expiresAt: _, ...receipt }) => ({ ...receipt, expectedStatus: 0 as const }))
        const command: AdminModerationBatchDecision = { decision, reason, rows }
        const result = await this.transport.proveAndDecideModerationBatch(command, ctx.signal)
        decided = true
        if (!ctx.isCurrent()) return
        this.removeItemsInPlace(targets)
        await this.refreshQueueQuietly(ctx, {
          key: decision === 1 ? 'admin.moderation.m65' : 'admin.moderation.m66',
          params: { count: result.count },
        })
      } catch (error) {
        let allReleased = true
        if (receipts && !decided) {
          allReleased = await this.releaseBatchClaims(receipts, ctx)
        }
        if (ctx.isCurrent()) {
          const conflict = batchConflict(error, targets)
          if (conflict) {
            await this.refreshQueueQuietly(ctx)
            this.s.failure = allReleased ? conflict : { ...conflict, key: 'admin.moderation.m64' }
            this.emitChange()
            return
          }
          if (repeatableConflict(error)) {
            await this.refreshQueueQuietly(ctx)
          }
        }
        throw error
      } finally {
        this.s.activeKey = null
        this.s.activeDecision = null
        this.emitChange()
      }
    }, error => {
      if (isPasskeyAbort(error)) return 'admin.passkeyCanceled'
      const conflict = batchConflict(error, targets)
      if (conflict) return conflict
      if (repeatableConflict(error)) return 'admin.moderation.m17'
      return this.s.notice ? 'admin.moderation.m25' : 'admin.moderation.m31'
    })
  }

  async openCommentHistory(row: AdminCommentCursor): Promise<void> {
    const nextArticle = String(row.articleId)
    const nextComment = row.commentId.toString()
    const changed = this.s.historyArticle !== nextArticle || this.s.historyComment !== nextComment
    this.s.historyArticle = nextArticle
    this.s.historyComment = nextComment
    if (changed) {
      this.historyChannel.cancel()
      this.clearHistoryInternal()
    }
    this.s.historyDialogOpen = true
    this.emitChange()
    await this.loadHistoryAndRevisions()
  }

  loadHistory(): void { this.loadRevisions(null) }
  loadRevisions(before: number | null = null): void {
    this.s.historyDialogOpen = true
    this.emitChange()
    void this.loadHistoryAndRevisions(before)
  }

  loadHistoryAndRevisions(before: number | null = null): Promise<boolean> | undefined {
    const { historyArticle: article, historyComment: comment } = this.s
    if (!validModerationCoordinates(article, comment) || this.historyChannel.pending || !this.scope.active) return undefined

    return this.historyChannel.run(async ctx => {
      const sameTarget = () => ctx.isCurrent() && article === this.s.historyArticle && comment === this.s.historyComment
      if (before) {
        const page = await this.transport.readCommentRevisions(article, comment, before, ctx.signal)
        if (!sameTarget()) return
        this.s.revisions = page
        this.emitChange()
      } else {
        const allow404 = <T>(promise: Promise<T>) => promise.catch(error => {
          if (error instanceof ApiError && error.status === 404) return null
          throw error
        })
        const [timeline, page] = await Promise.all([
          allow404(this.transport.readModerationTimeline(article, comment, ctx.signal)),
          allow404(this.transport.readCommentRevisions(article, comment, null, ctx.signal)),
        ])
        if (!sameTarget()) return
        this.s.history = timeline
        this.s.revisions = page
        if (!timeline && !page) this.s.historyError = 'admin.moderation.m13'
        this.emitChange()
      }
    }, {
      onStart: () => {
        this.s.historyError = ''
        if (!before) {
          this.s.history = null
          this.s.revisions = null
        }
      },
      onError: error => {
        if (error instanceof ApiError && error.status === 401) {
          this.s.historyDialogOpen = false
          this.clearReviewInternal()
          this.emitChange()
          this.hooks.onSessionLost?.(error)
        } else {
          this.s.historyError = error instanceof ApiError && error.status === 404 ? 'admin.moderation.m13' : 'admin.moderation.m14'
          this.emitChange()
        }
      },
    })
  }

  private removeItemsInPlace(targets: readonly AdminCommentCursor[]): void {
    const removed = new Set(targets.map(moderationCoordinate))
    if (this.s.queue) {
      this.s.queue = {
        ...this.s.queue,
        comments: this.s.queue.comments.filter(row => !removed.has(moderationCoordinate(row))),
      }
    }
    const nextSelected = new Set(this.s.selected)
    for (const key of removed) nextSelected.delete(key)
    this.s.selected = nextSelected
    this.emitChange()
  }

  private async refreshQueueQuietly(ctx: AdminOperationContext, notice?: ModerationDisplayMessage): Promise<void> {
    if (notice) {
      this.s.notice = notice
      this.emitChange()
    }
    try {
      const updated = await this.transport.readAdminCommentQueue(this.cursor, ctx.signal)
      if (!ctx.isCurrent()) return
      // If a later cursor page became empty after approving its last item, fall back to page 1.
      if (updated.comments.length === 0 && this.cursor !== null) {
        const firstPage = await this.transport.readAdminCommentQueue(null, ctx.signal)
        if (!ctx.isCurrent()) return
        this.cursor = null
        this.s.queue = firstPage
      } else {
        this.s.queue = updated
      }
      const present = new Set(this.s.queue.comments.map(moderationCoordinate))
      const kept = new Set<string>()
      for (const key of this.s.selected) {
        if (present.has(key)) kept.add(key)
      }
      this.s.selected = kept
      this.emitChange()
    } catch (error) {
      if (error instanceof ApiError && (error.status === 401 || error.status === 403)) throw error
      if (notice) throw error
    }
  }

  private async releaseSingleClaimQuietly(receipt: AdminModerationClaim, ctx: AdminOperationContext): Promise<void> {
    if (!ctx.isCurrent()) return
    try {
      await this.transport.releaseCommentClaim(receipt, ctx.signal)
    } catch (error) {
      if (error instanceof ApiError && (error.status === 401 || error.status === 403)) throw error
    }
  }

  private async releaseBatchClaims(receipts: readonly AdminModerationClaim[], ctx: AdminOperationContext): Promise<boolean> {
    if (!ctx.isCurrent()) return false
    const outcomes = await Promise.allSettled(
      receipts.map(receipt => this.transport.releaseCommentClaim(receipt, ctx.signal)),
    )
    if (!ctx.isCurrent()) return false
    let released = true
    for (const outcome of outcomes) {
      if (outcome.status === 'fulfilled') continue
      const error = outcome.reason
      if (error instanceof ApiError && (error.status === 401 || error.status === 403)) throw error
      if (!repeatableConflict(error)) released = false
    }
    return released
  }

  private runMain(
    task: (context: AdminOperationContext) => Promise<void>,
    explain: (error: unknown) => ModerationDisplayMessage,
  ): Promise<boolean> {
    return this.mainChannel.run(task, {
      onStart: () => {
        this.s.failure = ''
        this.s.notice = ''
      },
      onError: error => {
        if (error instanceof ApiError && error.status === 401) {
          this.clearReviewInternal()
          this.emitChange()
          this.hooks.onSessionLost?.(error)
        } else if (error instanceof ApiError && error.status === 403) {
          this.clearReviewInternal()
          this.s.failure = 'admin.moderation.m11'
          this.emitChange()
        } else {
          this.s.failure = explain(error)
          this.emitChange()
        }
      },
    })
  }

  private clearHistoryInternal(): void {
    this.s.history = null
    this.s.revisions = null
    this.s.historyError = ''
  }

  private clearReviewInternal(): void {
    this.cursor = null
    this.s = emptyModerationData()
  }

  private buildSnapshot(): AdminModerationState {
    return { ...this.s, busy: this.mainChannel.pending, historyLoading: this.historyChannel.pending }
  }

  private emitChange(): void {
    this._snapshot = this.buildSnapshot()
    for (const listener of this.listeners) listener()
  }
}
