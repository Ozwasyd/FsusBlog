const dateTimeCache = new Map<string, Intl.DateTimeFormat>()
const numberCache = new Map<string, Intl.NumberFormat>()

const MEDIUM_SHORT_OPTIONS: Intl.DateTimeFormatOptions = { dateStyle: 'medium', timeStyle: 'short' }

export function getDateTimeFormatter(
  locale: string,
  optionsKey: string,
  options: Intl.DateTimeFormatOptions,
): Intl.DateTimeFormat {
  const cacheKey = `${locale}\0${optionsKey}`
  let formatter = dateTimeCache.get(cacheKey)
  if (!formatter) {
    formatter = new Intl.DateTimeFormat(locale, options)
    dateTimeCache.set(cacheKey, formatter)
  }
  return formatter
}

export function getMediumShortDateTimeFormatter(locale: string): Intl.DateTimeFormat {
  return getDateTimeFormatter(locale, 'medium-short', MEDIUM_SHORT_OPTIONS)
}

export function getNumberFormatter(locale: string): Intl.NumberFormat {
  let formatter = numberCache.get(locale)
  if (!formatter) {
    formatter = new Intl.NumberFormat(locale)
    numberCache.set(locale, formatter)
  }
  return formatter
}
