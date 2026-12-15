// Generated from wire.schema.json (authoring POD records).
// Re-exported by web/contracts/wire.generated.ts.
import { podDecoder, podEncoder, podField, type PodValue } from './pod-record.ts';
import { WireLimits } from './wire-constants.generated.ts';

const _groupArticleMutationReason = {
  idempotencyKey: podField.uuid,
  reason: /* @__PURE__ */ podField.text(WireLimits.RollbackReasonBytes),
};

const _groupAuthoringWorkspaceSnapshotBase = {
  schemaVersion: podField.i32,
  revision: podField.i64,
  updatedAtUnixMs: podField.i64,
  activeArticleId: podField.i32,
  tabs: /* @__PURE__ */ podField.i32s(WireLimits.AuthoringWorkspaceTabs),
  skipped: podField.i32,
};

const _groupAuthoringWorkspaceCommandBase = {
  schemaVersion: podField.i32,
  expectedRevision: podField.i64,
  activeArticleId: podField.i32,
  tabs: /* @__PURE__ */ podField.i32s(WireLimits.AuthoringWorkspaceTabs),
};

const _groupAuthoringWorkspaceGroupPresentation = {
  inspectorOpen: podField.bool,
  secondaryActiveArticleId: podField.i32,
  secondaryTabs: /* @__PURE__ */ podField.i32s(WireLimits.AuthoringWorkspaceTabs),
  focusedGroup: podField.i32,
};

const _groupRecentOpenTarget = {
  requestId: podField.uuid,
  articleId: podField.i32,
  articleRevision: podField.i64,
};

const _groupArticleRevisionIdentity = {
  id: podField.i32,
  revision: podField.i64,
};

const _groupArticleTaxonomySelection = {
  categoryId: podField.i32,
  tagIds: /* @__PURE__ */ podField.i32s(WireLimits.TaxonomyTagCount),
};

const _groupArticleMutationIdentity = {
  id: podField.i32,
  expectedRevision: podField.i64,
  idempotencyKey: podField.uuid,
};

const _groupDraftText = {
  title: /* @__PURE__ */ podField.text(WireLimits.TitleBytes),
  body: /* @__PURE__ */ podField.text(WireLimits.BodyBytes),
};

const _groupArticleRightsSettings = {
  enabled: podField.bool,
  licenseType: /* @__PURE__ */ podField.text(WireLimits.ArticleRightsTokenBytes),
  copyrightHolder: /* @__PURE__ */ podField.text(WireLimits.ArticleRightsHolderBytes),
  copyrightYear: podField.i32,
  rightsStatement: /* @__PURE__ */ podField.text(WireLimits.ArticleRightsTextBytes),
  attributionTemplate: /* @__PURE__ */ podField.text(WireLimits.ArticleRightsTextBytes),
  copyPolicy: /* @__PURE__ */ podField.text(WireLimits.ArticleRightsTokenBytes),
  maxExcerptChars: podField.i32,
  allowCodeCopy: podField.bool,
  showPublicBadge: podField.bool,
  proofBindingEnabled: podField.bool,
};

const _groupCanvasEdgeIdentity = {
  canvasId: podField.uuid,
  edgeId: podField.uuid,
};

const _groupPropertyDefinitionMutationIdentity = {
  definitionId: podField.uuid,
  requestId: podField.uuid,
  schemaRevision: podField.i64,
  definitionRevision: podField.i64,
};

const _groupPropertyWorkspaceRevisions = {
  articleId: podField.i32,
  articleRevision: podField.i64,
  schemaRevision: podField.i64,
  valueRevision: podField.i64,
};

export type AuthoringWorkspaceSnapshot = PodValue<typeof _groupAuthoringWorkspaceSnapshotBase>;
export const encodeAuthoringWorkspaceSnapshot = /* @__PURE__ */ podEncoder(_groupAuthoringWorkspaceSnapshotBase);
export const decodeAuthoringWorkspaceSnapshot = /* @__PURE__ */ podDecoder(_groupAuthoringWorkspaceSnapshotBase);

export type AuthoringWorkspaceCommand = PodValue<typeof _groupAuthoringWorkspaceCommandBase>;
export const encodeAuthoringWorkspaceCommand = /* @__PURE__ */ podEncoder(_groupAuthoringWorkspaceCommandBase);
export const decodeAuthoringWorkspaceCommand = /* @__PURE__ */ podDecoder(_groupAuthoringWorkspaceCommandBase);

const authoringWorkspaceLayoutFields = {
  ..._groupAuthoringWorkspaceSnapshotBase,
  inspectorOpen: podField.bool,
};
export type AuthoringWorkspaceLayout = PodValue<typeof authoringWorkspaceLayoutFields>;
export const encodeAuthoringWorkspaceLayout = /* @__PURE__ */ podEncoder(authoringWorkspaceLayoutFields);
export const decodeAuthoringWorkspaceLayout = /* @__PURE__ */ podDecoder(authoringWorkspaceLayoutFields);

const authoringWorkspaceLayoutCommandFields = {
  ..._groupAuthoringWorkspaceCommandBase,
  inspectorOpen: podField.bool,
};
export type AuthoringWorkspaceLayoutCommand = PodValue<typeof authoringWorkspaceLayoutCommandFields>;
export const encodeAuthoringWorkspaceLayoutCommand = /* @__PURE__ */ podEncoder(authoringWorkspaceLayoutCommandFields);
export const decodeAuthoringWorkspaceLayoutCommand = /* @__PURE__ */ podDecoder(authoringWorkspaceLayoutCommandFields);

const authoringWorkspaceGroupsFields = {
  ..._groupAuthoringWorkspaceSnapshotBase,
  ..._groupAuthoringWorkspaceGroupPresentation,
};
export type AuthoringWorkspaceGroups = PodValue<typeof authoringWorkspaceGroupsFields>;
export const encodeAuthoringWorkspaceGroups = /* @__PURE__ */ podEncoder(authoringWorkspaceGroupsFields);
export const decodeAuthoringWorkspaceGroups = /* @__PURE__ */ podDecoder(authoringWorkspaceGroupsFields);

const authoringWorkspaceGroupsCommandFields = {
  ..._groupAuthoringWorkspaceCommandBase,
  ..._groupAuthoringWorkspaceGroupPresentation,
};
export type AuthoringWorkspaceGroupsCommand = PodValue<typeof authoringWorkspaceGroupsCommandFields>;
export const encodeAuthoringWorkspaceGroupsCommand = /* @__PURE__ */ podEncoder(authoringWorkspaceGroupsCommandFields);
export const decodeAuthoringWorkspaceGroupsCommand = /* @__PURE__ */ podDecoder(authoringWorkspaceGroupsCommandFields);

const authorRecentOpenCommandFields = {
  schemaVersion: podField.i32,
  expectedRevision: podField.i64,
  ..._groupRecentOpenTarget,
};
export type AuthorRecentOpenCommand = PodValue<typeof authorRecentOpenCommandFields>;
export const encodeAuthorRecentOpenCommand = /* @__PURE__ */ podEncoder(authorRecentOpenCommandFields);
export const decodeAuthorRecentOpenCommand = /* @__PURE__ */ podDecoder(authorRecentOpenCommandFields);

const authorRecentOpenReceiptFields = {
  schemaVersion: podField.i32,
  revision: podField.i64,
  ..._groupRecentOpenTarget,
  openedAtUnixMs: podField.i64,
};
export type AuthorRecentOpenReceipt = PodValue<typeof authorRecentOpenReceiptFields>;
export const encodeAuthorRecentOpenReceipt = /* @__PURE__ */ podEncoder(authorRecentOpenReceiptFields);
export const decodeAuthorRecentOpenReceipt = /* @__PURE__ */ podDecoder(authorRecentOpenReceiptFields);

const draftRecoveryScopeFields = {
  siteId: podField.uuid,
  userId: podField.uuid,
};
export type DraftRecoveryScope = PodValue<typeof draftRecoveryScopeFields>;
export const encodeDraftRecoveryScope = /* @__PURE__ */ podEncoder(draftRecoveryScopeFields);
export const decodeDraftRecoveryScope = /* @__PURE__ */ podDecoder(draftRecoveryScopeFields);

const draftTaxonomyFields = {
  ..._groupArticleRevisionIdentity,
  ..._groupArticleTaxonomySelection,
};
export type DraftTaxonomy = PodValue<typeof draftTaxonomyFields>;
export const encodeDraftTaxonomy = /* @__PURE__ */ podEncoder(draftTaxonomyFields);
export const decodeDraftTaxonomy = /* @__PURE__ */ podDecoder(draftTaxonomyFields);

const taxonomyAssignmentFields = {
  ..._groupArticleMutationIdentity,
  ..._groupArticleTaxonomySelection,
};
export type TaxonomyAssignment = PodValue<typeof taxonomyAssignmentFields>;
export const encodeTaxonomyAssignment = /* @__PURE__ */ podEncoder(taxonomyAssignmentFields);
export const decodeTaxonomyAssignment = /* @__PURE__ */ podDecoder(taxonomyAssignmentFields);

const draftFields = {
  ..._groupArticleRevisionIdentity,
  ..._groupDraftText,
  published: podField.bool,
};
export type Draft = PodValue<typeof draftFields>;
export const encodeDraft = /* @__PURE__ */ podEncoder(draftFields);
export const decodeDraft = /* @__PURE__ */ podDecoder(draftFields);

const draftRollbackFields = {
  id: podField.i32,
  expectedRevision: podField.i64,
  sourceRevision: podField.i64,
  ..._groupArticleMutationReason,
};
export type DraftRollback = PodValue<typeof draftRollbackFields>;
export const encodeDraftRollback = /* @__PURE__ */ podEncoder(draftRollbackFields);
export const decodeDraftRollback = /* @__PURE__ */ podDecoder(draftRollbackFields);

const articleRightsPolicyFields = {
  ..._groupArticleRevisionIdentity,
  present: podField.bool,
  ..._groupArticleRightsSettings,
};
export type ArticleRightsPolicy = PodValue<typeof articleRightsPolicyFields>;
export const encodeArticleRightsPolicy = /* @__PURE__ */ podEncoder(articleRightsPolicyFields);
export const decodeArticleRightsPolicy = /* @__PURE__ */ podDecoder(articleRightsPolicyFields);

const articleRightsCommandFields = {
  ..._groupArticleMutationIdentity,
  ..._groupArticleRightsSettings,
};
export type ArticleRightsCommand = PodValue<typeof articleRightsCommandFields>;
export const encodeArticleRightsCommand = /* @__PURE__ */ podEncoder(articleRightsCommandFields);
export const decodeArticleRightsCommand = /* @__PURE__ */ podDecoder(articleRightsCommandFields);

const articleScheduleFields = {
  ..._groupArticleRevisionIdentity,
  dueUnixMs: podField.i64,
  publishedRevision: podField.i64,
};
export type ArticleSchedule = PodValue<typeof articleScheduleFields>;
export const encodeArticleSchedule = /* @__PURE__ */ podEncoder(articleScheduleFields);
export const decodeArticleSchedule = /* @__PURE__ */ podDecoder(articleScheduleFields);

const articleScheduleCommandFields = {
  ..._groupArticleMutationIdentity,
  dueUnixMs: podField.i64,
};
export type ArticleScheduleCommand = PodValue<typeof articleScheduleCommandFields>;
export const encodeArticleScheduleCommand = /* @__PURE__ */ podEncoder(articleScheduleCommandFields);
export const decodeArticleScheduleCommand = /* @__PURE__ */ podDecoder(articleScheduleCommandFields);

const revisionComparisonFields = {
  ..._groupArticleRevisionIdentity,
  sourceRevision: podField.i64,
  ..._groupDraftText,
  sourceTitle: /* @__PURE__ */ podField.text(WireLimits.TitleBytes),
  sourceBody: /* @__PURE__ */ podField.text(WireLimits.BodyBytes),
};
export type RevisionComparison = PodValue<typeof revisionComparisonFields>;
export const encodeRevisionComparison = /* @__PURE__ */ podEncoder(revisionComparisonFields);
export const decodeRevisionComparison = /* @__PURE__ */ podDecoder(revisionComparisonFields);

const articleCommandFields = {
  ..._groupArticleMutationIdentity,
  ..._groupDraftText,
};
export type ArticleCommand = PodValue<typeof articleCommandFields>;
export const encodeArticleCommand = /* @__PURE__ */ podEncoder(articleCommandFields);
export const decodeArticleCommand = /* @__PURE__ */ podDecoder(articleCommandFields);

const articleBodyInsertionCommandFields = {
  ..._groupArticleMutationIdentity,
  ..._groupDraftText,
  offset: podField.i32,
  length: podField.i32,
};
export type ArticleBodyInsertionCommand = PodValue<typeof articleBodyInsertionCommandFields>;
export const encodeArticleBodyInsertionCommand = /* @__PURE__ */ podEncoder(articleBodyInsertionCommandFields);
export const decodeArticleBodyInsertionCommand = /* @__PURE__ */ podDecoder(articleBodyInsertionCommandFields);

const draftRevisionBodyInsertionFields = {
  ..._groupArticleRevisionIdentity,
  sourceRevision: podField.i64,
  available: podField.bool,
  offset: podField.i32,
  length: podField.i32,
  sourceDigest: /* @__PURE__ */ podField.text(WireLimits.ArticleBodyInsertionDigestBytes),
  digest: /* @__PURE__ */ podField.text(WireLimits.ArticleBodyInsertionDigestBytes),
  sourceBody: /* @__PURE__ */ podField.text(WireLimits.BodyBytes),
  body: /* @__PURE__ */ podField.text(WireLimits.BodyBytes),
};
export type DraftRevisionBodyInsertion = PodValue<typeof draftRevisionBodyInsertionFields>;
export const encodeDraftRevisionBodyInsertion = /* @__PURE__ */ podEncoder(draftRevisionBodyInsertionFields);
export const decodeDraftRevisionBodyInsertion = /* @__PURE__ */ podDecoder(draftRevisionBodyInsertionFields);

const canvasCreateFields = {
  ..._groupCanvasEdgeIdentity,
  hostArticleId: podField.i32,
  targetArticleId: podField.i32,
};
export type CanvasCreate = PodValue<typeof canvasCreateFields>;
export const encodeCanvasCreate = /* @__PURE__ */ podEncoder(canvasCreateFields);
export const decodeCanvasCreate = /* @__PURE__ */ podDecoder(canvasCreateFields);

const canvasCreatedFields = {
  ..._groupCanvasEdgeIdentity,
  canvasRevision: podField.i64,
};
export type CanvasCreated = PodValue<typeof canvasCreatedFields>;
export const encodeCanvasCreated = /* @__PURE__ */ podEncoder(canvasCreatedFields);
export const decodeCanvasCreated = /* @__PURE__ */ podDecoder(canvasCreatedFields);

const canvasPreviewFields = {
  ..._groupCanvasEdgeIdentity,
  canvasRevision: podField.i64,
  hostRevision: podField.i64,
  targetRevision: podField.i64,
  sourceOffset: podField.i32,
};
export type CanvasPreview = PodValue<typeof canvasPreviewFields>;
export const encodeCanvasPreview = /* @__PURE__ */ podEncoder(canvasPreviewFields);
export const decodeCanvasPreview = /* @__PURE__ */ podDecoder(canvasPreviewFields);

const canvasLinkPlanFields = {
  planId: podField.uuid,
  canvasRevision: podField.i64,
  hostArticleId: podField.i32,
  hostRevision: podField.i64,
  targetArticleId: podField.i32,
  targetRevision: podField.i64,
  sourceOffset: podField.i32,
  insertedMarkdown: /* @__PURE__ */ podField.text(WireLimits.CanvasInsertionBytes),
  expiresAtUnixSeconds: podField.i64,
};
export type CanvasLinkPlan = PodValue<typeof canvasLinkPlanFields>;
export const encodeCanvasLinkPlan = /* @__PURE__ */ podEncoder(canvasLinkPlanFields);
export const decodeCanvasLinkPlan = /* @__PURE__ */ podDecoder(canvasLinkPlanFields);

const canvasConfirmFields = {
  planId: podField.uuid,
};
export type CanvasConfirm = PodValue<typeof canvasConfirmFields>;
export const encodeCanvasConfirm = /* @__PURE__ */ podEncoder(canvasConfirmFields);
export const decodeCanvasConfirm = /* @__PURE__ */ podDecoder(canvasConfirmFields);

const canvasLinkedFields = {
  planId: podField.uuid,
  articleId: podField.i32,
  articleRevision: podField.i64,
  canvasRevision: podField.i64,
};
export type CanvasLinked = PodValue<typeof canvasLinkedFields>;
export const encodeCanvasLinked = /* @__PURE__ */ podEncoder(canvasLinkedFields);
export const decodeCanvasLinked = /* @__PURE__ */ podDecoder(canvasLinkedFields);

const propertyDefinitionCommandFields = {
  operation: podField.i32,
  ..._groupPropertyDefinitionMutationIdentity,
  machineKey: /* @__PURE__ */ podField.text(WireLimits.PropertyKeyBytes),
  label: /* @__PURE__ */ podField.text(WireLimits.PropertyLabelBytes),
};
export type PropertyDefinitionCommand = PodValue<typeof propertyDefinitionCommandFields>;
export const encodePropertyDefinitionCommand = /* @__PURE__ */ podEncoder(propertyDefinitionCommandFields);
export const decodePropertyDefinitionCommand = /* @__PURE__ */ podDecoder(propertyDefinitionCommandFields);

const propertyWorkspaceRequestFields = {
  ..._groupPropertyWorkspaceRevisions,
  afterKey: /* @__PURE__ */ podField.text(WireLimits.PropertyKeyBytes),
};
export type PropertyWorkspaceRequest = PodValue<typeof propertyWorkspaceRequestFields>;
export const encodePropertyWorkspaceRequest = /* @__PURE__ */ podEncoder(propertyWorkspaceRequestFields);
export const decodePropertyWorkspaceRequest = /* @__PURE__ */ podDecoder(propertyWorkspaceRequestFields);

const propertyFilterabilityCommandFields = {
  ..._groupPropertyDefinitionMutationIdentity,
  enabled: podField.bool,
};
export type PropertyFilterabilityCommand = PodValue<typeof propertyFilterabilityCommandFields>;
export const encodePropertyFilterabilityCommand = /* @__PURE__ */ podEncoder(propertyFilterabilityCommandFields);
export const decodePropertyFilterabilityCommand = /* @__PURE__ */ podDecoder(propertyFilterabilityCommandFields);

const propertyDefinitionProjectionCommandFields = {
  ..._groupPropertyDefinitionMutationIdentity,
  searchEligible: podField.bool,
  sortable: podField.bool,
};
export type PropertyDefinitionProjectionCommand = PodValue<typeof propertyDefinitionProjectionCommandFields>;
export const encodePropertyDefinitionProjectionCommand = /* @__PURE__ */ podEncoder(propertyDefinitionProjectionCommandFields);
export const decodePropertyDefinitionProjectionCommand = /* @__PURE__ */ podDecoder(propertyDefinitionProjectionCommandFields);

const propertyDefinitionProjectionFields = {
  definitionId: podField.uuid,
  schemaRevision: podField.i64,
  definitionRevision: podField.i64,
  deprecated: podField.bool,
  searchEligible: podField.bool,
  filterable: podField.bool,
  sortable: podField.bool,
  digest: /* @__PURE__ */ podField.text(WireLimits.PropertyDefinitionDigestBytes),
};
export type PropertyDefinitionProjection = PodValue<typeof propertyDefinitionProjectionFields>;
export const encodePropertyDefinitionProjection = /* @__PURE__ */ podEncoder(propertyDefinitionProjectionFields);
export const decodePropertyDefinitionProjection = /* @__PURE__ */ podDecoder(propertyDefinitionProjectionFields);

const propertyTextCommandFields = {
  ..._groupPropertyWorkspaceRevisions,
  definitionId: podField.uuid,
  definitionRevision: podField.i64,
  requestId: podField.uuid,
  remove: podField.bool,
  value: /* @__PURE__ */ podField.text(WireLimits.PropertyValueBytes),
};
export type PropertyTextCommand = PodValue<typeof propertyTextCommandFields>;
export const encodePropertyTextCommand = /* @__PURE__ */ podEncoder(propertyTextCommandFields);
export const decodePropertyTextCommand = /* @__PURE__ */ podDecoder(propertyTextCommandFields);

const propertyCommandReceiptFields = {
  definitionId: podField.uuid,
  schemaRevision: podField.i64,
  revision: podField.i64,
};
export type PropertyCommandReceipt = PodValue<typeof propertyCommandReceiptFields>;
export const encodePropertyCommandReceipt = /* @__PURE__ */ podEncoder(propertyCommandReceiptFields);
export const decodePropertyCommandReceipt = /* @__PURE__ */ podDecoder(propertyCommandReceiptFields);

const propertyValueBatchReceiptFields = {
  articleId: podField.i32,
  schemaRevision: podField.i64,
  valueRevision: podField.i64,
  requestId: podField.uuid,
};
export type PropertyValueBatchReceipt = PodValue<typeof propertyValueBatchReceiptFields>;
export const encodePropertyValueBatchReceipt = /* @__PURE__ */ podEncoder(propertyValueBatchReceiptFields);
export const decodePropertyValueBatchReceipt = /* @__PURE__ */ podDecoder(propertyValueBatchReceiptFields);
