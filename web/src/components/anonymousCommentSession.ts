import type { V3MlDsa65MgmtKeypair, V3PqCredential } from '../../contracts/v3-zk-comments'

const CREDENTIAL_STORAGE_KEY = 'fsus:v3:anon-cred:v1'
const RECEIPTS_STORAGE_KEY = 'fsus:v3:anon-receipts:v1'
const MAX_STORED_RECEIPTS = 20

interface StoredCredentialEntry {
  credential: V3PqCredential
  usedArticleIds: number[]
  storedAt: number
}

export interface StoredAnonymousReceipt {
  articleId: number
  commentId: number
  moderationStatus: number
  createdAt: number
  keypair: V3MlDsa65MgmtKeypair
}

let memoryCredential: StoredCredentialEntry | null = null
let inflightCredential: Promise<V3PqCredential> | null = null
let memoryReceipts: StoredAnonymousReceipt[] | null = null

function isValidCredential(value: unknown): value is V3PqCredential {
  if (!value || typeof value !== 'object') return false
  const candidate = value as Record<string, unknown>
  return typeof candidate.epoch === 'number' && Number.isInteger(candidate.epoch) && candidate.epoch > 0
    && typeof candidate.keyId === 'string' && candidate.keyId.length > 0
    && typeof candidate.algorithm === 'string' && candidate.algorithm.length > 0
    && typeof candidate.credentialMessage === 'string' && candidate.credentialMessage.length > 0
    && typeof candidate.credentialSignatureB64 === 'string' && candidate.credentialSignatureB64.length > 0
}

function readCredentialEntry(): StoredCredentialEntry | null {
  if (memoryCredential) return memoryCredential
  try {
    const raw = window.sessionStorage.getItem(CREDENTIAL_STORAGE_KEY)
    if (!raw) return null
    const parsed = JSON.parse(raw) as Partial<StoredCredentialEntry>
    if (!isValidCredential(parsed.credential) || !Array.isArray(parsed.usedArticleIds)) return null
    const entry: StoredCredentialEntry = {
      credential: parsed.credential,
      usedArticleIds: parsed.usedArticleIds.filter((id): id is number => typeof id === 'number' && Number.isInteger(id) && id > 0),
      storedAt: typeof parsed.storedAt === 'number' ? parsed.storedAt : Date.now(),
    }
    memoryCredential = entry
    return entry
  } catch {
    return null
  }
}

function writeCredentialEntry(entry: StoredCredentialEntry | null): void {
  memoryCredential = entry
  try {
    if (!entry) window.sessionStorage.removeItem(CREDENTIAL_STORAGE_KEY)
    else window.sessionStorage.setItem(CREDENTIAL_STORAGE_KEY, JSON.stringify(entry))
  } catch {
    // Graceful fallback to in-memory cache when sessionStorage is unavailable.
  }
}

export function getCachedCredentialForArticle(articleId: number): V3PqCredential | null {
  const entry = readCredentialEntry()
  if (!entry) return null
  if (entry.usedArticleIds.includes(articleId)) return null
  return entry.credential
}

export function invalidateAnonymousCredential(): void {
  writeCredentialEntry(null)
}

export function markCredentialUsedForArticle(credential: V3PqCredential, articleId: number): void {
  const entry = readCredentialEntry()
  if (!entry || entry.credential.credentialMessage !== credential.credentialMessage) {
    writeCredentialEntry({ credential, usedArticleIds: [articleId], storedAt: Date.now() })
    return
  }
  if (entry.usedArticleIds.includes(articleId)) return
  writeCredentialEntry({
    ...entry,
    usedArticleIds: [...entry.usedArticleIds, articleId],
  })
}

async function fetchFreshCredential(): Promise<V3PqCredential> {
  if (inflightCredential) return inflightCredential
  const task = (async () => {
    const { acquirePqMixedCredential } = await import('../../contracts/v3-zk-comments')
    const credential = await acquirePqMixedCredential()
    writeCredentialEntry({ credential, usedArticleIds: [], storedAt: Date.now() })
    return credential
  })()
  inflightCredential = task
  try {
    return await task
  } finally {
    if (inflightCredential === task) inflightCredential = null
  }
}

export function warmAnonymousCredential(articleId: number): Promise<V3PqCredential> {
  const cached = getCachedCredentialForArticle(articleId)
  if (cached) return Promise.resolve(cached)
  return fetchFreshCredential()
}

export function acquireFreshAnonymousCredential(): Promise<V3PqCredential> {
  invalidateAnonymousCredential()
  return fetchFreshCredential()
}

function isValidReceipt(value: unknown): value is StoredAnonymousReceipt {
  if (!value || typeof value !== 'object') return false
  const item = value as Record<string, unknown>
  const kp = item.keypair as Record<string, unknown> | undefined
  return typeof item.articleId === 'number' && Number.isInteger(item.articleId) && item.articleId > 0
    && typeof item.commentId === 'number' && Number.isInteger(item.commentId) && item.commentId > 0
    && typeof item.moderationStatus === 'number'
    && typeof item.createdAt === 'number'
    && Boolean(kp && kp.algorithm === 'ML_DSA_65' && typeof kp.publicKeyHex === 'string' && typeof kp.seedB64 === 'string')
}

function readAllReceipts(): StoredAnonymousReceipt[] {
  if (memoryReceipts) return memoryReceipts
  try {
    const raw = window.localStorage.getItem(RECEIPTS_STORAGE_KEY)
    if (!raw) return []
    const parsed = JSON.parse(raw)
    if (!Array.isArray(parsed)) return []
    const valid = parsed.filter(isValidReceipt).slice(0, MAX_STORED_RECEIPTS)
    memoryReceipts = valid
    return valid
  } catch {
    return []
  }
}

function writeAllReceipts(entries: StoredAnonymousReceipt[]): void {
  const trimmed = entries.slice(0, MAX_STORED_RECEIPTS)
  memoryReceipts = trimmed
  try {
    if (!trimmed.length) window.localStorage.removeItem(RECEIPTS_STORAGE_KEY)
    else window.localStorage.setItem(RECEIPTS_STORAGE_KEY, JSON.stringify(trimmed))
  } catch {
    // Graceful fallback to in-memory storage when localStorage is unavailable.
  }
}

export function loadArticleAnonymousReceipts(articleId: number): StoredAnonymousReceipt[] {
  return readAllReceipts().filter(item => item.articleId === articleId)
}

export function saveAnonymousReceipt(entry: StoredAnonymousReceipt): StoredAnonymousReceipt[] {
  const next = [
    entry,
    ...readAllReceipts().filter(item => !(item.articleId === entry.articleId && item.commentId === entry.commentId)),
  ]
  writeAllReceipts(next)
  return next.filter(item => item.articleId === entry.articleId)
}

export function updateAnonymousReceiptStatus(
  articleId: number,
  commentId: number,
  moderationStatus: number,
): StoredAnonymousReceipt[] {
  const next = readAllReceipts().map(item =>
    item.articleId === articleId && item.commentId === commentId
      ? { ...item, moderationStatus }
      : item)
  writeAllReceipts(next)
  return next.filter(item => item.articleId === articleId)
}

export function removeAnonymousReceipt(articleId: number, commentId: number): StoredAnonymousReceipt[] {
  const next = readAllReceipts().filter(item => !(item.articleId === articleId && item.commentId === commentId))
  writeAllReceipts(next)
  return next.filter(item => item.articleId === articleId)
}
