import catalog from '../../../Contracts/site-locales.json' with { type: 'json' }

export type PublicMessage = keyof typeof catalog.en
export type ReadingLocale = keyof typeof catalog

export function readingText(locale: ReadingLocale, key: PublicMessage, params?: Record<string, string | number>) {
  const message = catalog[locale][key]
  return params ? message.replace(/\{([A-Za-z][A-Za-z0-9_]*)\}/g, (token, name: string) =>
    Object.hasOwn(params, name) ? String(params[name]) : token) : message
}
