import type { SiteCompliance, SiteSeo } from '../contracts/site-config'

const legalTextFields = [
  'copyrightOwner', 'copyrightText', 'contentLicenseName', 'contentLicenseUrl', 'icpRecordNumber',
  'icpRecordUrl', 'policeRecordNumber', 'policeRecordUrl', 'operatorName', 'contactEmail',
] as const
export type PublicChromeLegal = Pick<SiteCompliance, 'regionMode' | 'copyrightStartYear' | typeof legalTextFields[number]>
export type IndexChromeLegal = PublicChromeLegal & Pick<SiteCompliance, 'policeBadgeIconUrl'>
type IndexChromeBrand = Pick<SiteSeo, 'title' | 'author' | 'siteLogoUrl' | 'siteLogoDarkUrl' | 'siteWordmarkUrl'>

function isChromeText(value: unknown): value is string {
  return typeof value === 'string' && !/[\u0000\uD800-\uDFFF]/u.test(value)
}

function isLegal(value: unknown): value is PublicChromeLegal {
  if (!value || typeof value !== 'object' || Array.isArray(value)) return false
  const fields = value as Record<string, unknown>
  const year = fields.copyrightStartYear
  return (fields.regionMode === 'global' || fields.regionMode === 'mainland-cn') &&
    (year === null || (typeof year === 'number' && Number.isInteger(year) && year >= 1 && year <= 9999)) &&
    legalTextFields.every(field => isChromeText(fields[field]))
}

function isIndexLegal(legal: PublicChromeLegal): legal is IndexChromeLegal {
  return 'policeBadgeIconUrl' in legal && isChromeText(legal.policeBadgeIconUrl)
}

export function readPublicChrome(payload?: string) {
  if (!payload || payload.length > 4096) return
  let value: unknown
  try {
    value = JSON.parse(payload)
  } catch {
    return
  }
  if (!Array.isArray(value) || value.length !== 2) return
  const [brand, legal]: unknown[] = value
  if (!Array.isArray(brand) || !brand.every(isChromeText) || (legal !== null && !isLegal(legal))) return
  return { brand, legal }
}

export function readIndexChrome(head: HTMLHeadElement): { brand: IndexChromeBrand; legal: IndexChromeLegal | null } | undefined {
  const entries = head.querySelectorAll<HTMLMetaElement>('meta[name="fsus-public-chrome"]')
  if (entries.length !== 1) return
  const value = readPublicChrome(entries[0].content)
  if (!value || value.brand.length !== 5 || (value.legal !== null && !isIndexLegal(value.legal))) return
  const [siteLogoUrl, siteLogoDarkUrl, siteWordmarkUrl, title, author] = value.brand
  return { brand: { siteLogoUrl, siteLogoDarkUrl, siteWordmarkUrl, title, author }, legal: value.legal }
}
