const dateTimeCache = new Map<string, Intl.DateTimeFormat>()
const numberCache = new Map<string, Intl.NumberFormat>()

const MEDIUM_SHORT_OPTIONS: Intl.DateTimeFormatOptions = { dateStyle: 'medium', timeStyle: 'short' }

const pad2 = (value: number) => String(value).padStart(2, '0')
const pad4 = (value: number) => String(value).padStart(4, '0')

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

/** Formats a UTC instant as YYYY-MM-DD in the browser's local calendar timezone. */
export function formatLocalIsoDate(value: number | Date): string {
  const d = value instanceof Date ? value : new Date(value)
  if (!Number.isFinite(d.valueOf())) return ''
  return `${pad4(d.getFullYear())}-${pad2(d.getMonth() + 1)}-${pad2(d.getDate())}`
}

/** Formats a UTC instant as canonical RFC 3339 / ISO-8601 UTC string for <time datetime>. */
export function toUtcIsoString(value: number | Date): string {
  const d = value instanceof Date ? value : new Date(value)
  return Number.isFinite(d.valueOf()) ? d.toISOString() : ''
}

/** Formats a UTC unix-ms instant as YYYY-MM-DDTHH:MM:SS in local wall-clock time for <input type="datetime-local">. */
export function formatLocalDateTimeInput(unixMs: number): string {
  const d = new Date(unixMs)
  if (!Number.isFinite(d.valueOf())) return ''
  return `${pad4(d.getFullYear())}-${pad2(d.getMonth() + 1)}-${pad2(d.getDate())}T${pad2(d.getHours())}:${pad2(d.getMinutes())}:${pad2(d.getSeconds())}`
}

/**
 * Parses a <input type="datetime-local"> value (YYYY-MM-DDTHH:MM[:SS]) in the browser's local timezone
 * into UTC unix milliseconds (bigint). Rejects invalid calendar dates and nonexistent DST spring-forward
 * local wall-clock times by verifying local calendar component round-trip parity.
 */
export function parseLocalDateTimeInput(value: string): bigint {
  const match = /^(\d{4})-(\d{2})-(\d{2})T(\d{2}):(\d{2})(?::(\d{2}))?$/.exec(value.trim())
  if (!match) return 0n
  const year = Number(match[1])
  const month = Number(match[2])
  const day = Number(match[3])
  const hour = Number(match[4])
  const minute = Number(match[5])
  const second = match[6] ? Number(match[6]) : 0
  if (year < 1970 || month < 1 || month > 12 || day < 1 || day > 31 ||
      hour > 23 || minute > 59 || second > 59) return 0n
  const local = new Date(year, month - 1, day, hour, minute, second, 0)
  const millis = local.valueOf()
  if (!Number.isFinite(millis) || millis <= 0) return 0n
  if (local.getFullYear() !== year || local.getMonth() !== month - 1 || local.getDate() !== day ||
      local.getHours() !== hour || local.getMinutes() !== minute || local.getSeconds() !== second) {
    return 0n
  }
  return BigInt(millis)
}

/** Returns a concise human label for the browser's local timezone (e.g. "Asia/Shanghai, UTC+08:00"). */
export function localTimeZoneLabel(referenceMs = Date.now()): string {
  const offsetMin = -new Date(referenceMs).getTimezoneOffset()
  const sign = offsetMin >= 0 ? '+' : '-'
  const abs = Math.abs(offsetMin)
  const utcOffset = `UTC${sign}${pad2(Math.floor(abs / 60))}:${pad2(abs % 60)}`
  const iana = Intl.DateTimeFormat().resolvedOptions().timeZone
  return iana && iana !== 'UTC' ? `${iana} (${utcOffset})` : utcOffset
}

/** Formats a UTC traffic analytics bucket label (hourly RFC 3339 or daily YYYY-MM-DD), keeping UTC explicit in full views. */
export function formatSeriesLabel(label: string, compact = false): string {
  if (label.endsWith('Z') && label.includes('T')) {
    return compact ? label.slice(11, 16) : `${label.slice(5, 10)} ${label.slice(11, 16)} UTC`
  }
  return compact ? label.slice(5) : `${label} UTC`
}
