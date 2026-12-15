import { ProtocolError, encodeFrame } from './aeds.ts';
import { request, siteSessionHeader } from './client.ts';
import { commentEligibility } from './comment-eligibility.ts';
import { decodePublicCommentSubmissionResult, encodePublicCommentSubmission, encodePublicCommentReply } from './wire-records-public.generated.ts';
import { FrameType, WireHeaders, WireRoutes } from './wire-constants.generated.ts';

export { commentEligibility };

export async function submitPublicComment(articleId: number, publication: bigint, displayName: string, body: string, key: string,
  signal: AbortSignal, reply?: { parent: string; session: string }, powExempt = false) {
  const command = { articleId, publication, displayName, body, idempotencyKey: key, explicitPublic: true };
  if (reply && (!/^[1-9][0-9]{0,18}$/.test(reply.parent) || BigInt.asIntN(64, BigInt(reply.parent)) !== BigInt(reply.parent)))
    throw new ProtocolError('Invalid AEDS comment reply target');
  const frame = reply ? encodeFrame(FrameType.PublicCommentReply, encodePublicCommentReply({ ...command, parentId: BigInt(reply.parent) }))
    : encodeFrame(FrameType.PublicCommentSubmission, encodePublicCommentSubmission(command));
  const headers = new Headers(siteSessionHeader(reply?.session));
  headers.set(WireHeaders.ClientMutationId, key);
  const submitPath = reply ? WireRoutes.SubmitPublicCommentReply : WireRoutes.SubmitPublicComment;
  const decode = (payload: Uint8Array) => {
    const result = decodePublicCommentSubmissionResult(payload);
    if (result.articleId !== articleId || result.commentId <= 0n ||
        result.moderationStatus < 0 || result.moderationStatus > 3)
      throw new ProtocolError('Invalid AEDS public comment confirmation');
    return result;
  };
  if (powExempt) {
    return request(submitPath, FrameType.PublicCommentSubmissionResult, decode, signal, 'POST', frame, headers);
  }
  const { requestWithScopedPow } = await import('./pow.ts');
  return requestWithScopedPow({
    challengePath: reply ? WireRoutes.PublicCommentReplyPow : WireRoutes.PublicCommentPowChallenge,
    submitPath,
    expected: FrameType.PublicCommentSubmissionResult,
    decode,
    body: frame,
    signal,
    headers,
  });
}
