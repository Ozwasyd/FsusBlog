// Generated from wire.schema.json (admin POD records).
// Re-exported by web/contracts/wire.generated.ts.
import { podDecoder, podEncoder, podField, type PodValue } from './pod-record.ts';
import { WireLimits, AdminSignInState, ArticleTrashPurgeDisposition } from './wire-constants.generated.ts';

const _groupCommentIdentity = {
  articleId: podField.i32,
  commentId: podField.i64,
};

const _groupAdminModerationClaimWitness = {
  commentVersion: podField.i64,
  claimToken: /* @__PURE__ */ podField.text(WireLimits.AdminModerationClaimTokenBytes),
  claimGeneration: podField.i64,
  claimVersion: podField.i64,
};

const _groupAdminModerationIntentFields = {
  articleId: podField.i32,
  commentId: podField.i64,
  expectedStatus: podField.i32,
  decision: podField.i32,
  reason: /* @__PURE__ */ podField.text(WireLimits.AdminModerationReasonBytes),
};

const _groupAdminArticleRollbackIntentFields = {
  articleId: podField.i32,
  expectedRevision: podField.i64,
  expectedPublicationId: podField.i64,
  sourceRevision: podField.i64,
  idempotencyKey: podField.uuid,
  reason: /* @__PURE__ */ podField.text(WireLimits.RollbackReasonBytes),
};

const _groupArticleReceiptRevisions = {
  articleId: podField.i32,
  revision: podField.i64,
  sourceRevision: podField.i64,
};

const _groupPublicationTransition = {
  publicationNo: podField.i32,
  transitionedUnixMs: podField.i64,
  rightsSnapshotId: podField.i64,
  responsibilitySnapshotId: podField.i64,
  targetStatus: podField.i32,
};

const _groupArticleMutationReason = {
  idempotencyKey: podField.uuid,
  reason: /* @__PURE__ */ podField.text(WireLimits.RollbackReasonBytes),
};

const _groupAdminArticleTrashPublicationCoordinates = {
  articleId: podField.i32,
  expectedRevision: podField.i64,
  sourceRevision: podField.i64,
  sourcePublicationId: podField.i64,
};

const _groupAdminSiteConfigFields = {
  title: /* @__PURE__ */ podField.text(WireLimits.SiteConfigTitleBytes),
  description: /* @__PURE__ */ podField.text(WireLimits.SiteConfigDescriptionBytes),
  author: /* @__PURE__ */ podField.text(WireLimits.SiteConfigAuthorBytes),
  ogImage: /* @__PURE__ */ podField.text(WireLimits.SiteConfigUrlBytes),
  faviconSvgUrl: /* @__PURE__ */ podField.text(WireLimits.SiteConfigUrlBytes),
  faviconIcoUrl: /* @__PURE__ */ podField.text(WireLimits.SiteConfigUrlBytes),
  faviconPngUrl: /* @__PURE__ */ podField.text(WireLimits.SiteConfigUrlBytes),
  appleTouchIconUrl: /* @__PURE__ */ podField.text(WireLimits.SiteConfigUrlBytes),
  manifestName: /* @__PURE__ */ podField.text(WireLimits.SiteConfigShortTextBytes),
  manifestShortName: /* @__PURE__ */ podField.text(WireLimits.SiteConfigShortTextBytes),
  pwaIcon192Url: /* @__PURE__ */ podField.text(WireLimits.SiteConfigUrlBytes),
  pwaIcon512Url: /* @__PURE__ */ podField.text(WireLimits.SiteConfigUrlBytes),
  pwaMaskableIconUrl: /* @__PURE__ */ podField.text(WireLimits.SiteConfigUrlBytes),
  themeColor: /* @__PURE__ */ podField.text(WireLimits.SiteConfigColorBytes),
  backgroundColor: /* @__PURE__ */ podField.text(WireLimits.SiteConfigColorBytes),
  siteLogoUrl: /* @__PURE__ */ podField.text(WireLimits.SiteConfigUrlBytes),
  siteLogoDarkUrl: /* @__PURE__ */ podField.text(WireLimits.SiteConfigUrlBytes),
  siteWordmarkUrl: /* @__PURE__ */ podField.text(WireLimits.SiteConfigUrlBytes),
  complianceEnabled: podField.bool,
  regionMode: /* @__PURE__ */ podField.text(WireLimits.SiteConfigRegionBytes),
  copyrightStartYear: podField.i32,
  copyrightOwner: /* @__PURE__ */ podField.text(WireLimits.SiteConfigShortTextBytes),
  copyrightText: /* @__PURE__ */ podField.text(WireLimits.SiteConfigCopyrightTextBytes),
  contentLicenseName: /* @__PURE__ */ podField.text(WireLimits.SiteConfigShortTextBytes),
  contentLicenseUrl: /* @__PURE__ */ podField.text(WireLimits.SiteConfigUrlBytes),
  icpRecordNumber: /* @__PURE__ */ podField.text(WireLimits.SiteConfigRecordNumberBytes),
  icpRecordUrl: /* @__PURE__ */ podField.text(WireLimits.SiteConfigUrlBytes),
  policeRecordNumber: /* @__PURE__ */ podField.text(WireLimits.SiteConfigRecordNumberBytes),
  policeRecordUrl: /* @__PURE__ */ podField.text(WireLimits.SiteConfigUrlBytes),
  policeBadgeIconUrl: /* @__PURE__ */ podField.text(WireLimits.SiteConfigUrlBytes),
  operatorName: /* @__PURE__ */ podField.text(WireLimits.SiteConfigShortTextBytes),
  contactEmail: /* @__PURE__ */ podField.text(WireLimits.SiteConfigShortTextBytes),
};

const adminSignInFields = {
  startedAt: podField.i64,
  expiresAt: podField.i64,
  endedAt: podField.i64,
  state: /* @__PURE__ */ podField.enumU8(AdminSignInState),
};
export type AdminSignIn = PodValue<typeof adminSignInFields>;
const adminSignInField = /* @__PURE__ */ podField.record(adminSignInFields);

const adminReaderAccountFields = {
  userId: podField.uuid,
  accountId: podField.i32,
  name: /* @__PURE__ */ podField.text(WireLimits.NameBytes),
  displayName: /* @__PURE__ */ podField.text(WireLimits.PublicCommentHandleBytes),
  enabled: podField.bool,
  generation: podField.i64,
  passkeyCount: podField.i32,
  hasRecoveryKey: podField.bool,
  hasTotp: podField.bool,
  activeSessionCount: podField.i32,
  commentCount: podField.i32,
  registeredAtUnixMs: podField.i64,
  lastUsedAtUnixMs: podField.i64,
  lastGovernanceAtUnixMs: podField.i64,
  lastGovernanceActor: /* @__PURE__ */ podField.text(WireLimits.NameBytes),
  lastGovernanceReason: /* @__PURE__ */ podField.text(WireLimits.AdminReaderReasonBytes),
};
export type AdminReaderAccount = PodValue<typeof adminReaderAccountFields>;
const adminReaderAccountField = /* @__PURE__ */ podField.record(adminReaderAccountFields);

export type AdminModerationClaimRequest = PodValue<typeof _groupCommentIdentity>;
export const encodeAdminModerationClaimRequest = /* @__PURE__ */ podEncoder(_groupCommentIdentity);
export const decodeAdminModerationClaimRequest = /* @__PURE__ */ podDecoder(_groupCommentIdentity);

const adminModerationClaimFields = {
  ..._groupCommentIdentity,
  ..._groupAdminModerationClaimWitness,
  expiresAt: podField.i64,
};
export type AdminModerationClaim = PodValue<typeof adminModerationClaimFields>;
export const encodeAdminModerationClaim = /* @__PURE__ */ podEncoder(adminModerationClaimFields);
export const decodeAdminModerationClaim = /* @__PURE__ */ podDecoder(adminModerationClaimFields);

const adminModerationDecisionFields = {
  ..._groupAdminModerationIntentFields,
  ..._groupAdminModerationClaimWitness,
};
export type AdminModerationDecision = PodValue<typeof adminModerationDecisionFields>;
export const encodeAdminModerationDecision = /* @__PURE__ */ podEncoder(adminModerationDecisionFields);
export const decodeAdminModerationDecision = /* @__PURE__ */ podDecoder(adminModerationDecisionFields);

export type AdminModerationIntent = PodValue<typeof _groupAdminModerationIntentFields>;
export const encodeAdminModerationIntent = /* @__PURE__ */ podEncoder(_groupAdminModerationIntentFields);
export const decodeAdminModerationIntent = /* @__PURE__ */ podDecoder(_groupAdminModerationIntentFields);

const adminSessionSnapshotFields = {
  handle: /* @__PURE__ */ podField.text(WireLimits.NameBytes),
  generation: podField.i64,
  expiresAt: podField.i64,
};
export type AdminSessionSnapshot = PodValue<typeof adminSessionSnapshotFields>;
export const encodeAdminSessionSnapshot = /* @__PURE__ */ podEncoder(adminSessionSnapshotFields);
export const decodeAdminSessionSnapshot = /* @__PURE__ */ podDecoder(adminSessionSnapshotFields);

const adminOperationsStatusFields = {
  snapshotReady: podField.bool,
  publicationWatermark: podField.i64,
  pendingPublicationEvents: podField.i64,
  oldestPendingAt: podField.i64,
};
export type AdminOperationsStatus = PodValue<typeof adminOperationsStatusFields>;
export const encodeAdminOperationsStatus = /* @__PURE__ */ podEncoder(adminOperationsStatusFields);
export const decodeAdminOperationsStatus = /* @__PURE__ */ podDecoder(adminOperationsStatusFields);

const adminRiskReadinessFields = {
  publicReadMode: podField.i32,
  rootWriteMode: podField.i32,
  replyWriteMode: podField.i32,
  forwardingMode: podField.i32,
  dynamicRisk: podField.i32,
  strongAnonymous: podField.i32,
};
export type AdminRiskReadiness = PodValue<typeof adminRiskReadinessFields>;
export const encodeAdminRiskReadiness = /* @__PURE__ */ podEncoder(adminRiskReadinessFields);
export const decodeAdminRiskReadiness = /* @__PURE__ */ podDecoder(adminRiskReadinessFields);

const adminRootCommentPowPolicyFields = {
  generation: podField.i64,
  digest: /* @__PURE__ */ podField.text(WireLimits.RootCommentPowDigestBytes),
  proofSeconds: podField.i32,
  previousSeconds: podField.i32,
};
export type AdminRootCommentPowPolicy = PodValue<typeof adminRootCommentPowPolicyFields>;
export const encodeAdminRootCommentPowPolicy = /* @__PURE__ */ podEncoder(adminRootCommentPowPolicyFields);
export const decodeAdminRootCommentPowPolicy = /* @__PURE__ */ podDecoder(adminRootCommentPowPolicyFields);

const adminRootCommentPowCommandFields = {
  expectedGeneration: podField.i64,
  expectedDigest: /* @__PURE__ */ podField.text(WireLimits.RootCommentPowDigestBytes),
  proofSeconds: podField.i32,
  rollback: podField.bool,
};
export type AdminRootCommentPowCommand = PodValue<typeof adminRootCommentPowCommandFields>;
export const encodeAdminRootCommentPowCommand = /* @__PURE__ */ podEncoder(adminRootCommentPowCommandFields);
export const decodeAdminRootCommentPowCommand = /* @__PURE__ */ podDecoder(adminRootCommentPowCommandFields);

const adminClusterStatusFields = {
  mode: podField.i32,
  nodeId: /* @__PURE__ */ podField.text(WireLimits.AdminClusterNodeIdBytes),
  instanceId: podField.uuid,
  buildVersion: /* @__PURE__ */ podField.text(WireLimits.AdminClusterVersionBytes),
  startedAt: podField.i64,
  observedAt: podField.i64,
  leaseAgeMs: podField.i32,
  snapshotReady: podField.bool,
};
export type AdminClusterStatus = PodValue<typeof adminClusterStatusFields>;
export const encodeAdminClusterStatus = /* @__PURE__ */ podEncoder(adminClusterStatusFields);
export const decodeAdminClusterStatus = /* @__PURE__ */ podDecoder(adminClusterStatusFields);

const adminSignInHistorySnapshotFields = {
  generation: podField.i64,
  signIns: /* @__PURE__ */ podField.list(adminSignInField, WireLimits.AdminSignInHistoryMaxItems, 25),
};
export type AdminSignInHistorySnapshot = PodValue<typeof adminSignInHistorySnapshotFields>;
export const encodeAdminSignInHistorySnapshot = /* @__PURE__ */ podEncoder(adminSignInHistorySnapshotFields);
export const decodeAdminSignInHistorySnapshot = /* @__PURE__ */ podDecoder(adminSignInHistorySnapshotFields);

const adminReaderAccountPageFields = {
  total: podField.i32,
  enabledTotal: podField.i32,
  disabledTotal: podField.i32,
  hasMore: podField.bool,
  nextCursorAccountId: podField.i32,
  nextCursorUserId: podField.uuid,
  items: /* @__PURE__ */ podField.list(adminReaderAccountField, WireLimits.AdminReaderPageSize, 83),
};
export type AdminReaderAccountPage = PodValue<typeof adminReaderAccountPageFields>;
export const encodeAdminReaderAccountPage = /* @__PURE__ */ podEncoder(adminReaderAccountPageFields);
export const decodeAdminReaderAccountPage = /* @__PURE__ */ podDecoder(adminReaderAccountPageFields);

const adminReaderStatusCommandFields = {
  userId: podField.uuid,
  expectedGeneration: podField.i64,
  targetEnabled: podField.bool,
  idempotencyKey: podField.uuid,
  reason: /* @__PURE__ */ podField.text(WireLimits.AdminReaderReasonBytes),
};
export type AdminReaderStatusCommand = PodValue<typeof adminReaderStatusCommandFields>;
export const encodeAdminReaderStatusCommand = /* @__PURE__ */ podEncoder(adminReaderStatusCommandFields);
export const decodeAdminReaderStatusCommand = /* @__PURE__ */ podDecoder(adminReaderStatusCommandFields);

const adminReaderStatusReceiptFields = {
  userId: podField.uuid,
  enabled: podField.bool,
  generation: podField.i64,
  revokedSessionCount: podField.i32,
  happenedAtUnixMs: podField.i64,
  replayed: podField.bool,
};
export type AdminReaderStatusReceipt = PodValue<typeof adminReaderStatusReceiptFields>;
export const encodeAdminReaderStatusReceipt = /* @__PURE__ */ podEncoder(adminReaderStatusReceiptFields);
export const decodeAdminReaderStatusReceipt = /* @__PURE__ */ podDecoder(adminReaderStatusReceiptFields);

const adminHandleCommandFields = {
  expectedHandle: /* @__PURE__ */ podField.text(WireLimits.AdminHandleBytes),
  newHandle: /* @__PURE__ */ podField.text(WireLimits.AdminHandleBytes),
  idempotencyKey: podField.uuid,
};
export type AdminHandleCommand = PodValue<typeof adminHandleCommandFields>;
export const encodeAdminHandleCommand = /* @__PURE__ */ podEncoder(adminHandleCommandFields);
export const decodeAdminHandleCommand = /* @__PURE__ */ podDecoder(adminHandleCommandFields);

const adminHandleReceiptFields = {
  handle: /* @__PURE__ */ podField.text(WireLimits.AdminHandleBytes),
  happenedAtUnixMs: podField.i64,
  replayed: podField.bool,
};
export type AdminHandleReceipt = PodValue<typeof adminHandleReceiptFields>;
export const encodeAdminHandleReceipt = /* @__PURE__ */ podEncoder(adminHandleReceiptFields);
export const decodeAdminHandleReceipt = /* @__PURE__ */ podDecoder(adminHandleReceiptFields);

export type AdminArticleRollbackIntent = PodValue<typeof _groupAdminArticleRollbackIntentFields>;
export const encodeAdminArticleRollbackIntent = /* @__PURE__ */ podEncoder(_groupAdminArticleRollbackIntentFields);
export const decodeAdminArticleRollbackIntent = /* @__PURE__ */ podDecoder(_groupAdminArticleRollbackIntentFields);

const adminArticleRollbackPreviewFields = {
  articleId: podField.i32,
  currentRevision: podField.i64,
  currentPublicationId: podField.i64,
  sourceRevision: podField.i64,
  sourcePublicationId: podField.i64,
  sourceTitle: /* @__PURE__ */ podField.text(WireLimits.TitleBytes),
  packageComplete: podField.bool,
  blockingReason: podField.i32,
};
export type AdminArticleRollbackPreview = PodValue<typeof adminArticleRollbackPreviewFields>;
export const encodeAdminArticleRollbackPreview = /* @__PURE__ */ podEncoder(adminArticleRollbackPreviewFields);
export const decodeAdminArticleRollbackPreview = /* @__PURE__ */ podDecoder(adminArticleRollbackPreviewFields);

const adminArticleRollbackReceiptFields = {
  ..._groupArticleReceiptRevisions,
  previousPublicationId: podField.i64,
  publicationId: podField.i64,
  publicationNo: podField.i32,
  publishedUnixMs: podField.i64,
  rightsSnapshotId: podField.i64,
  responsibilitySnapshotId: podField.i64,
};
export type AdminArticleRollbackReceipt = PodValue<typeof adminArticleRollbackReceiptFields>;
export const encodeAdminArticleRollbackReceipt = /* @__PURE__ */ podEncoder(adminArticleRollbackReceiptFields);
export const decodeAdminArticleRollbackReceipt = /* @__PURE__ */ podDecoder(adminArticleRollbackReceiptFields);

const adminArticleDraftRollbackIntentFields = {
  ..._groupAdminArticleRollbackIntentFields,
  targetStatus: podField.i32,
};
export type AdminArticleDraftRollbackIntent = PodValue<typeof adminArticleDraftRollbackIntentFields>;
export const encodeAdminArticleDraftRollbackIntent = /* @__PURE__ */ podEncoder(adminArticleDraftRollbackIntentFields);
export const decodeAdminArticleDraftRollbackIntent = /* @__PURE__ */ podDecoder(adminArticleDraftRollbackIntentFields);

const adminArticleDraftRollbackReceiptFields = {
  ..._groupArticleReceiptRevisions,
  previousPublicationId: podField.i64,
  privateReleaseId: podField.i64,
  ..._groupPublicationTransition,
};
export type AdminArticleDraftRollbackReceipt = PodValue<typeof adminArticleDraftRollbackReceiptFields>;
export const encodeAdminArticleDraftRollbackReceipt = /* @__PURE__ */ podEncoder(adminArticleDraftRollbackReceiptFields);
export const decodeAdminArticleDraftRollbackReceipt = /* @__PURE__ */ podDecoder(adminArticleDraftRollbackReceiptFields);

const adminArticleArchiveIntentFields = {
  articleId: podField.i32,
  expectedRevision: podField.i64,
  expectedReleaseId: podField.i64,
  sourceRevision: podField.i64,
  ..._groupArticleMutationReason,
  targetStatus: podField.i32,
};
export type AdminArticleArchiveIntent = PodValue<typeof adminArticleArchiveIntentFields>;
export const encodeAdminArticleArchiveIntent = /* @__PURE__ */ podEncoder(adminArticleArchiveIntentFields);
export const decodeAdminArticleArchiveIntent = /* @__PURE__ */ podDecoder(adminArticleArchiveIntentFields);

const adminArticleArchiveReceiptFields = {
  ..._groupArticleReceiptRevisions,
  previousReleaseId: podField.i64,
  releaseId: podField.i64,
  ..._groupPublicationTransition,
};
export type AdminArticleArchiveReceipt = PodValue<typeof adminArticleArchiveReceiptFields>;
export const encodeAdminArticleArchiveReceipt = /* @__PURE__ */ podEncoder(adminArticleArchiveReceiptFields);
export const decodeAdminArticleArchiveReceipt = /* @__PURE__ */ podDecoder(adminArticleArchiveReceiptFields);

const adminArticleArchivePreviewFields = {
  articleId: podField.i32,
  revision: podField.i64,
  privateReleaseId: podField.i64,
  title: /* @__PURE__ */ podField.text(WireLimits.TitleBytes),
  markdown: /* @__PURE__ */ podField.text(WireLimits.BodyBytes),
};
export type AdminArticleArchivePreview = PodValue<typeof adminArticleArchivePreviewFields>;
export const encodeAdminArticleArchivePreview = /* @__PURE__ */ podEncoder(adminArticleArchivePreviewFields);
export const decodeAdminArticleArchivePreview = /* @__PURE__ */ podDecoder(adminArticleArchivePreviewFields);

const adminArticleTrashRestoreIntentFields = {
  articleId: podField.i32,
  expectedRevision: podField.i64,
  idempotencyKey: podField.uuid,
};
export type AdminArticleTrashRestoreIntent = PodValue<typeof adminArticleTrashRestoreIntentFields>;
export const encodeAdminArticleTrashRestoreIntent = /* @__PURE__ */ podEncoder(adminArticleTrashRestoreIntentFields);
export const decodeAdminArticleTrashRestoreIntent = /* @__PURE__ */ podDecoder(adminArticleTrashRestoreIntentFields);

const adminArticleTrashRestoreReceiptFields = {
  articleId: podField.i32,
  revision: podField.i64,
};
export type AdminArticleTrashRestoreReceipt = PodValue<typeof adminArticleTrashRestoreReceiptFields>;
export const encodeAdminArticleTrashRestoreReceipt = /* @__PURE__ */ podEncoder(adminArticleTrashRestoreReceiptFields);
export const decodeAdminArticleTrashRestoreReceipt = /* @__PURE__ */ podDecoder(adminArticleTrashRestoreReceiptFields);

const adminArticleTrashPublicationPreviewFields = {
  ..._groupAdminArticleTrashPublicationCoordinates,
  title: /* @__PURE__ */ podField.text(WireLimits.TitleBytes),
};
export type AdminArticleTrashPublicationPreview = PodValue<typeof adminArticleTrashPublicationPreviewFields>;
export const encodeAdminArticleTrashPublicationPreview = /* @__PURE__ */ podEncoder(adminArticleTrashPublicationPreviewFields);
export const decodeAdminArticleTrashPublicationPreview = /* @__PURE__ */ podDecoder(adminArticleTrashPublicationPreviewFields);

const adminArticleTrashPublicationIntentFields = {
  ..._groupAdminArticleTrashPublicationCoordinates,
  ..._groupArticleMutationReason,
};
export type AdminArticleTrashPublicationIntent = PodValue<typeof adminArticleTrashPublicationIntentFields>;
export const encodeAdminArticleTrashPublicationIntent = /* @__PURE__ */ podEncoder(adminArticleTrashPublicationIntentFields);
export const decodeAdminArticleTrashPublicationIntent = /* @__PURE__ */ podDecoder(adminArticleTrashPublicationIntentFields);

const adminArticleTrashPublicationReceiptFields = {
  ..._groupArticleReceiptRevisions,
  sourcePublicationId: podField.i64,
  publicationId: podField.i64,
};
export type AdminArticleTrashPublicationReceipt = PodValue<typeof adminArticleTrashPublicationReceiptFields>;
export const encodeAdminArticleTrashPublicationReceipt = /* @__PURE__ */ podEncoder(adminArticleTrashPublicationReceiptFields);
export const decodeAdminArticleTrashPublicationReceipt = /* @__PURE__ */ podDecoder(adminArticleTrashPublicationReceiptFields);

const adminArticleTrashPurgePreviewFields = {
  articleId: podField.i32,
  expectedRevision: podField.i64,
  disposition: /* @__PURE__ */ podField.enumU8(ArticleTrashPurgeDisposition),
  blockingCanvasCount: podField.i32,
  title: /* @__PURE__ */ podField.text(WireLimits.TitleBytes),
};
export type AdminArticleTrashPurgePreview = PodValue<typeof adminArticleTrashPurgePreviewFields>;
export const encodeAdminArticleTrashPurgePreview = /* @__PURE__ */ podEncoder(adminArticleTrashPurgePreviewFields);
export const decodeAdminArticleTrashPurgePreview = /* @__PURE__ */ podDecoder(adminArticleTrashPurgePreviewFields);

const adminArticleTrashPurgeIntentFields = {
  articleId: podField.i32,
  expectedRevision: podField.i64,
  disposition: /* @__PURE__ */ podField.enumU8(ArticleTrashPurgeDisposition),
  idempotencyKey: podField.uuid,
};
export type AdminArticleTrashPurgeIntent = PodValue<typeof adminArticleTrashPurgeIntentFields>;
export const encodeAdminArticleTrashPurgeIntent = /* @__PURE__ */ podEncoder(adminArticleTrashPurgeIntentFields);
export const decodeAdminArticleTrashPurgeIntent = /* @__PURE__ */ podDecoder(adminArticleTrashPurgeIntentFields);

const adminArticleTrashPurgeReceiptFields = {
  articleId: podField.i32,
  expectedRevision: podField.i64,
  disposition: /* @__PURE__ */ podField.enumU8(ArticleTrashPurgeDisposition),
};
export type AdminArticleTrashPurgeReceipt = PodValue<typeof adminArticleTrashPurgeReceiptFields>;
export const encodeAdminArticleTrashPurgeReceipt = /* @__PURE__ */ podEncoder(adminArticleTrashPurgeReceiptFields);
export const decodeAdminArticleTrashPurgeReceipt = /* @__PURE__ */ podDecoder(adminArticleTrashPurgeReceiptFields);

const adminSitePagesFields = {
  configuredMask: podField.i32,
};
export type AdminSitePages = PodValue<typeof adminSitePagesFields>;
export const encodeAdminSitePages = /* @__PURE__ */ podEncoder(adminSitePagesFields);
export const decodeAdminSitePages = /* @__PURE__ */ podDecoder(adminSitePagesFields);

const adminSitePageRevisionFields = {
  slug: /* @__PURE__ */ podField.text(WireLimits.AdminSitePageSlugBytes),
  revision: podField.i64,
  digest: /* @__PURE__ */ podField.text(WireLimits.AdminSitePageDigestBytes),
  markdown: /* @__PURE__ */ podField.text(WireLimits.PageContentBytes),
};
export type AdminSitePageRevision = PodValue<typeof adminSitePageRevisionFields>;
export const encodeAdminSitePageRevision = /* @__PURE__ */ podEncoder(adminSitePageRevisionFields);
export const decodeAdminSitePageRevision = /* @__PURE__ */ podDecoder(adminSitePageRevisionFields);

const adminSitePagePublishFields = {
  slug: /* @__PURE__ */ podField.text(WireLimits.AdminSitePageSlugBytes),
  expectedRevision: podField.i64,
  expectedDigest: /* @__PURE__ */ podField.text(WireLimits.AdminSitePageDigestBytes),
  markdown: /* @__PURE__ */ podField.text(WireLimits.PageContentBytes),
};
export type AdminSitePagePublish = PodValue<typeof adminSitePagePublishFields>;
export const encodeAdminSitePagePublish = /* @__PURE__ */ podEncoder(adminSitePagePublishFields);
export const decodeAdminSitePagePublish = /* @__PURE__ */ podDecoder(adminSitePagePublishFields);

const adminSiteConfigStateFields = {
  revision: podField.i64,
  digest: /* @__PURE__ */ podField.text(WireLimits.AdminSiteConfigDigestBytes),
  origin: /* @__PURE__ */ podField.text(WireLimits.SiteConfigUrlBytes),
  ..._groupAdminSiteConfigFields,
};
export type AdminSiteConfigState = PodValue<typeof adminSiteConfigStateFields>;
export const encodeAdminSiteConfigState = /* @__PURE__ */ podEncoder(adminSiteConfigStateFields);
export const decodeAdminSiteConfigState = /* @__PURE__ */ podDecoder(adminSiteConfigStateFields);

const adminSiteConfigCommandFields = {
  expectedRevision: podField.i64,
  expectedDigest: /* @__PURE__ */ podField.text(WireLimits.AdminSiteConfigDigestBytes),
  ..._groupAdminSiteConfigFields,
};
export type AdminSiteConfigCommand = PodValue<typeof adminSiteConfigCommandFields>;
export const encodeAdminSiteConfigCommand = /* @__PURE__ */ podEncoder(adminSiteConfigCommandFields);
export const decodeAdminSiteConfigCommand = /* @__PURE__ */ podDecoder(adminSiteConfigCommandFields);

const adminAppearanceStateFields = {
  revision: podField.i64,
  theme: /* @__PURE__ */ podField.text(WireLimits.AdminAppearanceDigestBytes),
  font: /* @__PURE__ */ podField.text(WireLimits.AdminAppearanceDigestBytes),
  serving: podField.bool,
  canRollback: podField.bool,
  previousTheme: /* @__PURE__ */ podField.text(WireLimits.AdminAppearanceDigestBytes),
  previousFont: /* @__PURE__ */ podField.text(WireLimits.AdminAppearanceDigestBytes),
};
export type AdminAppearanceState = PodValue<typeof adminAppearanceStateFields>;
export const encodeAdminAppearanceState = /* @__PURE__ */ podEncoder(adminAppearanceStateFields);
export const decodeAdminAppearanceState = /* @__PURE__ */ podDecoder(adminAppearanceStateFields);

const adminAppearanceCommandFields = {
  expectedRevision: podField.i64,
  currentTheme: /* @__PURE__ */ podField.text(WireLimits.AdminAppearanceDigestBytes),
  currentFont: /* @__PURE__ */ podField.text(WireLimits.AdminAppearanceDigestBytes),
  theme: /* @__PURE__ */ podField.text(WireLimits.AdminAppearanceDigestBytes),
  font: /* @__PURE__ */ podField.text(WireLimits.AdminAppearanceDigestBytes),
  rollback: podField.bool,
};
export type AdminAppearanceCommand = PodValue<typeof adminAppearanceCommandFields>;
export const encodeAdminAppearanceCommand = /* @__PURE__ */ podEncoder(adminAppearanceCommandFields);
export const decodeAdminAppearanceCommand = /* @__PURE__ */ podDecoder(adminAppearanceCommandFields);

const adminAppearanceFontDetailFields = {
  id: /* @__PURE__ */ podField.text(WireLimits.AdminAppearanceIdBytes),
  version: /* @__PURE__ */ podField.text(WireLimits.AdminAppearanceVersionBytes),
  archiveDigest: /* @__PURE__ */ podField.text(WireLimits.AdminAppearanceDigestBytes),
  name: /* @__PURE__ */ podField.text(WireLimits.AdminAppearanceFontMetadataBytes),
  family: /* @__PURE__ */ podField.text(WireLimits.AdminAppearanceFontMetadataBytes),
  licenseName: /* @__PURE__ */ podField.text(WireLimits.AdminAppearanceFontLicenseNameBytes),
  licenseText: /* @__PURE__ */ podField.text(WireLimits.AdminAppearanceFontLicenseBytes),
  faceWeight: podField.i32,
  faceStyle: /* @__PURE__ */ podField.text(WireLimits.AdminAppearanceFontLicenseNameBytes),
  faceDigest: /* @__PURE__ */ podField.text(WireLimits.AdminAppearanceDigestBytes),
  faceBytes: podField.i32,
  unicodeRange: /* @__PURE__ */ podField.text(WireLimits.AdminAppearanceFontUnicodeRangeBytes),
  sourceKind: /* @__PURE__ */ podField.text(WireLimits.AdminAppearanceFontLicenseNameBytes),
  sourcePackage: /* @__PURE__ */ podField.text(WireLimits.AdminAppearanceFontMetadataBytes),
  sourceVersion: /* @__PURE__ */ podField.text(WireLimits.AdminAppearanceVersionBytes),
  sourceUpstream: /* @__PURE__ */ podField.text(WireLimits.AdminAppearanceFontMetadataBytes),
};
export type AdminAppearanceFontDetail = PodValue<typeof adminAppearanceFontDetailFields>;
export const encodeAdminAppearanceFontDetail = /* @__PURE__ */ podEncoder(adminAppearanceFontDetailFields);
export const decodeAdminAppearanceFontDetail = /* @__PURE__ */ podDecoder(adminAppearanceFontDetailFields);
