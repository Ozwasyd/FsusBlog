// Generated from wire.schema.json (account POD records).
// Re-exported by web/contracts/wire.generated.ts.
import { podDecoder, podEncoder, podField, type PodValue } from './pod-record.ts';
import { WireLimits } from './wire-constants.generated.ts';

const recoveryKeyOperationFields = {
  operation: podField.i32,
};
export type RecoveryKeyOperation = PodValue<typeof recoveryKeyOperationFields>;
export const encodeRecoveryKeyOperation = /* @__PURE__ */ podEncoder(recoveryKeyOperationFields);
export const decodeRecoveryKeyOperation = /* @__PURE__ */ podDecoder(recoveryKeyOperationFields);

const recoveryKeyIssuedFields = {
  key: /* @__PURE__ */ podField.text(WireLimits.RecoveryKeyBytes),
  version: podField.i64,
  createdAt: podField.i64,
};
export type RecoveryKeyIssued = PodValue<typeof recoveryKeyIssuedFields>;
export const encodeRecoveryKeyIssued = /* @__PURE__ */ podEncoder(recoveryKeyIssuedFields);
export const decodeRecoveryKeyIssued = /* @__PURE__ */ podDecoder(recoveryKeyIssuedFields);

const recoveryKeyStatusFields = {
  active: podField.bool,
};
export type RecoveryKeyStatus = PodValue<typeof recoveryKeyStatusFields>;
export const encodeRecoveryKeyStatus = /* @__PURE__ */ podEncoder(recoveryKeyStatusFields);
export const decodeRecoveryKeyStatus = /* @__PURE__ */ podDecoder(recoveryKeyStatusFields);

const recoveryKeyVerifyFields = {
  key: /* @__PURE__ */ podField.text(WireLimits.RecoveryKeyBytes),
};
export type RecoveryKeyVerify = PodValue<typeof recoveryKeyVerifyFields>;
export const encodeRecoveryKeyVerify = /* @__PURE__ */ podEncoder(recoveryKeyVerifyFields);
export const decodeRecoveryKeyVerify = /* @__PURE__ */ podDecoder(recoveryKeyVerifyFields);

const siteDisplayNameStateFields = {
  displayName: /* @__PURE__ */ podField.text(WireLimits.PublicCommentHandleBytes),
};
export type SiteDisplayNameState = PodValue<typeof siteDisplayNameStateFields>;
export const encodeSiteDisplayNameState = /* @__PURE__ */ podEncoder(siteDisplayNameStateFields);
export const decodeSiteDisplayNameState = /* @__PURE__ */ podDecoder(siteDisplayNameStateFields);

const siteDisplayNameCommandFields = {
  displayName: /* @__PURE__ */ podField.text(WireLimits.PublicCommentHandleBytes),
};
export type SiteDisplayNameCommand = PodValue<typeof siteDisplayNameCommandFields>;
export const encodeSiteDisplayNameCommand = /* @__PURE__ */ podEncoder(siteDisplayNameCommandFields);
export const decodeSiteDisplayNameCommand = /* @__PURE__ */ podDecoder(siteDisplayNameCommandFields);

const signInFields = {
  ticket: /* @__PURE__ */ podField.text(WireLimits.TicketBytes),
};
export type SignIn = PodValue<typeof signInFields>;
export const encodeSignIn = /* @__PURE__ */ podEncoder(signInFields);
export const decodeSignIn = /* @__PURE__ */ podDecoder(signInFields);

const sessionFields = {
  name: /* @__PURE__ */ podField.text(WireLimits.NameBytes),
  generation: podField.i64,
  canAuthor: podField.bool,
};
export type Session = PodValue<typeof sessionFields>;
export const encodeSession = /* @__PURE__ */ podEncoder(sessionFields);
export const decodeSession = /* @__PURE__ */ podDecoder(sessionFields);
