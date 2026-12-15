import { encodeFrame, ProtocolError } from './aeds.ts';
import { post, request } from './internal/http.ts';
import { decodeArticleSchedule, encodeArticleScheduleCommand, type ArticleSchedule, type ArticleScheduleCommand } from './wire-records-authoring.generated.ts';
import { FrameType, WireHeaders, WireRoutes } from './wire-constants.generated.ts';

export type { ArticleSchedule } from './wire-records-authoring.generated.ts';

export function readArticleSchedule(id: number, revision: bigint, signal?: AbortSignal): Promise<ArticleSchedule> {
  const path = WireRoutes.DraftSchedule.replace('{id:int}', String(id));
  return request(`${path}?revision=${revision}`, FrameType.ArticleSchedule, revisionResponse(id, revision), signal);
}

export function setArticleSchedule(input: ArticleScheduleCommand, signal?: AbortSignal): Promise<ArticleSchedule> {
  return post(WireRoutes.DraftScheduleCommand, FrameType.ArticleSchedule,
    revisionResponse(input.id, input.expectedRevision + 1n), signal,
    encodeFrame(FrameType.ArticleScheduleCommand, encodeArticleScheduleCommand(input)),
    { [WireHeaders.ClientMutationId]: input.idempotencyKey });
}

function revisionResponse(id: number, revision: bigint) {
  return (data: Uint8Array): ArticleSchedule => {
    const value = decodeArticleSchedule(data);
    if (value.id !== id || value.revision !== revision || value.revision <= 0n ||
        value.dueUnixMs < 0n || value.dueUnixMs > 253402300799999n ||
        value.publishedRevision < 0n || value.publishedRevision > revision)
      throw new ProtocolError('Invalid article schedule receipt');
    return value;
  };
}
