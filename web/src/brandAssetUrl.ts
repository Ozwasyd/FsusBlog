const assetSegmentPattern = /^[A-Za-z0-9._-]+$/

export function safeBrandAssetUrl(raw: string): string {
  const value = raw.trim()
  if (!value || /\s|\\/.test(value)) return ''
  if (value.startsWith('/assets/')) {
    const rest = value.slice('/assets/'.length)
    return rest.length > 0 && rest.split('/').every(seg => seg.length > 0 && seg !== '.' && seg !== '..' && assetSegmentPattern.test(seg))
      ? value
      : ''
  }
  if (/[@?#]/.test(value)) return ''
  const parsed = URL.parse(value)
  return parsed?.protocol === 'https:' && parsed.hostname.length > 0 && !parsed.username && !parsed.password ? parsed.href : ''
}
