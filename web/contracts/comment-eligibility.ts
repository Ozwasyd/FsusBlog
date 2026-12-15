import { ProtocolError } from './aeds.ts';
import { request } from './client.ts';
import { decodePublicCommentEligibility } from './wire-records-public.generated.ts';
import { FrameType, WireHeaders, WireRoutes } from './wire-constants.generated.ts';

export async function commentEligibility(articleId: number, publication: bigint, signal: AbortSignal) {
  const route = WireRoutes.PublicCommentEligibility.replace('{articleId:int}', String(articleId));
  return request(`${route}?publication=${publication}`, FrameType.PublicCommentEligibility, (payload, headers) => {
    const value = decodePublicCommentEligibility(payload);
    if (value.articleId !== articleId || value.publication !== publication || !value.displayName.trim())
      throw new ProtocolError('AEDS comment eligibility publication mismatch');
    const reply = headers.get(WireHeaders.CommentReplyEnabled);
    if (reply !== null && reply !== '1') throw new ProtocolError('Invalid AEDS comment reply availability');
    const powExempt = headers.get(WireHeaders.PublicCommentPowExempt);
    if (powExempt !== null && powExempt !== '1') throw new ProtocolError('Invalid AEDS comment PoW exemption');
    return { ...value, canReply: reply === '1', powExempt: powExempt === '1' };
  }, signal);
}
