// Generated from wire.schema.json (public POD records).
// Re-exported by web/contracts/wire.generated.ts.
import { podDecoder, podEncoder, podField, type PodValue } from './pod-record.ts';
import { WireLimits, PublicSearchTotalRelation, PublicSearchMatchTier, PublicSearchSnippetField } from './wire-constants.generated.ts';

const _groupCommentIdentity = {
  articleId: podField.i32,
  commentId: podField.i64,
};

const _groupCommentPublication = {
  articleId: podField.i32,
  publication: podField.i64,
};

const _groupPublicCommentText = {
  displayName: /* @__PURE__ */ podField.text(WireLimits.PublicCommentHandleBytes),
  body: /* @__PURE__ */ podField.text(WireLimits.PublicCommentBodyBytes),
};

const publicSearchHighlightFields = {
  start: podField.i32,
  end: podField.i32,
};
export type PublicSearchHighlight = PodValue<typeof publicSearchHighlightFields>;
const publicSearchHighlightField = /* @__PURE__ */ podField.record(publicSearchHighlightFields);

const publicSearchTagFields = {
  id: podField.i32,
  name: /* @__PURE__ */ podField.text(WireLimits.TaxonomyNameBytes),
};
export type PublicSearchTag = PodValue<typeof publicSearchTagFields>;
const publicSearchTagField = /* @__PURE__ */ podField.record(publicSearchTagFields);

const publicSearchHitFields = {
  id: podField.i32,
  revision: podField.i64,
  revisionNo: podField.i32,
  publication: podField.i64,
  publicationNo: podField.i32,
  publishedAtUnixMs: podField.i64,
  createdAtUnixMs: podField.i64,
  views: podField.i32,
  categoryId: podField.i32,
  categoryName: /* @__PURE__ */ podField.text(WireLimits.TaxonomyNameBytes),
  tags: /* @__PURE__ */ podField.list(publicSearchTagField, WireLimits.TaxonomyTagCount, 8),
  title: /* @__PURE__ */ podField.text(WireLimits.TitleBytes),
  summary: /* @__PURE__ */ podField.text(WireLimits.PublicSearchSummaryBytes),
  matchTier: /* @__PURE__ */ podField.enumU8(PublicSearchMatchTier),
  snippetField: /* @__PURE__ */ podField.enumU8(PublicSearchSnippetField),
  snippet: /* @__PURE__ */ podField.text(WireLimits.PublicSearchSnippetMaxBytes),
  highlights: /* @__PURE__ */ podField.list(publicSearchHighlightField, WireLimits.PublicSearchMaxHighlights, 8),
};
export type PublicSearchHit = PodValue<typeof publicSearchHitFields>;
const publicSearchHitField = /* @__PURE__ */ podField.record(publicSearchHitFields);

const publicCommentEligibilityFields = {
  ..._groupCommentPublication,
  displayName: /* @__PURE__ */ podField.text(WireLimits.PublicCommentHandleBytes),
};
export type PublicCommentEligibility = PodValue<typeof publicCommentEligibilityFields>;
export const encodePublicCommentEligibility = /* @__PURE__ */ podEncoder(publicCommentEligibilityFields);
export const decodePublicCommentEligibility = /* @__PURE__ */ podDecoder(publicCommentEligibilityFields);

const commentAuthorEditDetailFields = {
  ..._groupCommentPublication,
  currentVersion: podField.i64,
  body: /* @__PURE__ */ podField.text(WireLimits.PublicCommentBodyBytes),
};
export type CommentAuthorEditDetail = PodValue<typeof commentAuthorEditDetailFields>;
export const encodeCommentAuthorEditDetail = /* @__PURE__ */ podEncoder(commentAuthorEditDetailFields);
export const decodeCommentAuthorEditDetail = /* @__PURE__ */ podDecoder(commentAuthorEditDetailFields);

const publicCommentSubmissionFields = {
  ..._groupCommentPublication,
  idempotencyKey: podField.uuid,
  explicitPublic: podField.bool,
  ..._groupPublicCommentText,
};
export type PublicCommentSubmission = PodValue<typeof publicCommentSubmissionFields>;
export const encodePublicCommentSubmission = /* @__PURE__ */ podEncoder(publicCommentSubmissionFields);
export const decodePublicCommentSubmission = /* @__PURE__ */ podDecoder(publicCommentSubmissionFields);

const publicCommentReplyFields = {
  ..._groupCommentPublication,
  parentId: podField.i64,
  ..._groupPublicCommentText,
  idempotencyKey: podField.uuid,
  explicitPublic: podField.bool,
};
export type PublicCommentReply = PodValue<typeof publicCommentReplyFields>;
export const encodePublicCommentReply = /* @__PURE__ */ podEncoder(publicCommentReplyFields);
export const decodePublicCommentReply = /* @__PURE__ */ podDecoder(publicCommentReplyFields);

const publicCommentSubmissionResultFields = {
  ..._groupCommentIdentity,
  moderationStatus: podField.i32,
  replayed: podField.bool,
};
export type PublicCommentSubmissionResult = PodValue<typeof publicCommentSubmissionResultFields>;
export const encodePublicCommentSubmissionResult = /* @__PURE__ */ podEncoder(publicCommentSubmissionResultFields);
export const decodePublicCommentSubmissionResult = /* @__PURE__ */ podDecoder(publicCommentSubmissionResultFields);

const subscriptionPreferenceRequestFields = {
  email: /* @__PURE__ */ podField.text(WireLimits.SubscriptionEmailBytes),
  channel: podField.i32,
};
export type SubscriptionPreferenceRequest = PodValue<typeof subscriptionPreferenceRequestFields>;
export const encodeSubscriptionPreferenceRequest = /* @__PURE__ */ podEncoder(subscriptionPreferenceRequestFields);
export const decodeSubscriptionPreferenceRequest = /* @__PURE__ */ podDecoder(subscriptionPreferenceRequestFields);

const publicSearchResultFields = {
  generation: podField.i64,
  profileVersion: podField.i32,
  analyzerVersion: podField.i32,
  totalCount: podField.i32,
  totalRelation: /* @__PURE__ */ podField.enumU8(PublicSearchTotalRelation),
  primaryCount: podField.i32,
  relaxedCount: podField.i32,
  hasMore: podField.bool,
  nextCursor: /* @__PURE__ */ podField.text(WireLimits.PublicSearchCursorMaxBytes),
  items: /* @__PURE__ */ podField.list(publicSearchHitField, WireLimits.PublicSearchMaxPageSize, 78),
};
export type PublicSearchResult = PodValue<typeof publicSearchResultFields>;
export const encodePublicSearchResult = /* @__PURE__ */ podEncoder(publicSearchResultFields);
export const decodePublicSearchResult = /* @__PURE__ */ podDecoder(publicSearchResultFields);
