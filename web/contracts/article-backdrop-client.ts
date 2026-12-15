import { ProtocolError } from './aeds.ts'
import {
  decodeArticleBackdrop, encodeArticleBackdropCommand,
  type ArticleBackdropCommand, type ArticleBackdropState,
} from './article-backdrop.ts'
import type { Draft } from './client.ts'
import { post, sessionGet, siteSessionHeader } from './internal/http.ts'
import { decodeDraft } from './wire-records-authoring.generated.ts'
import { FrameType, WireHeaders, WireRoutes } from './wire-constants.generated.ts'

export function draftBackdrop(
  id: number,
  revision: bigint,
  session: string,
  signal: AbortSignal,
): Promise<ArticleBackdropState> {
  const path = WireRoutes.DraftBackdrop.replace('{id:int}', String(id))
  const query = new URLSearchParams({ revision: String(revision) })
  return sessionGet(`${path}?${query}`, FrameType.ArticleBackdrop, payload => {
    const state = decodeArticleBackdrop(payload)
    if (state.articleId !== id || state.revision !== revision) {
      throw new ProtocolError('Invalid article backdrop coordinates')
    }
    return state
  }, signal, session)
}

export function saveDraftBackdrop(
  input: ArticleBackdropCommand,
  session: string,
  signal: AbortSignal,
): Promise<Draft> {
  const headers = new Headers(siteSessionHeader(session))
  headers.set(WireHeaders.ClientMutationId, input.commandId)
  return post(WireRoutes.ArticleBackdropSave, FrameType.Draft, payload => {
    const draft = decodeDraft(payload)
    if (draft.id !== input.articleId || draft.revision !== input.expectedRevision + 1n) {
      throw new ProtocolError('Invalid article backdrop save receipt')
    }
    return draft
  }, signal, encodeArticleBackdropCommand(input), headers)
}
