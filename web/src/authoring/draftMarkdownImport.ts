import { WireLimits } from '../../contracts/wire-constants.generated.ts'

const invalidSurrogate = /[\uD800-\uDFFF]/u
const headerBytes = WireLimits.TitleBytes * 6 + 128
const maxGenericFrontmatterCharacters = 16_384
export const maxDraftMarkdownCharacters = 200_000 + headerBytes
const maxDraftMarkdownBytes = WireLimits.BodyBytes + headerBytes
const exportedHeader = /^---\r?\nfsusFormat: fsusblog-markdown-v2\r?\ntitle: ("[^\r\n]*")\r?\nrevision: ([1-9][0-9]{0,18})\r?\n---\r?\n/
const frontmatterOpen = /^\uFEFF?---[ \t]*(?:\r\n|\r|\n)/
const yamlKeyLine = /^[A-Za-z_][A-Za-z0-9_-]*[ \t]*:/
const yamlTitleLine = /^title[ \t]*:[ \t]*(.*)$/i
const markdownHeadingLine = /^#[ \t]+(.+?)(?:[ \t]+#+[ \t]*)?$/

export type DraftMarkdown = Readonly<{ title: string; body: string }>

type FrontmatterResult =
  | Readonly<{ kind: 'none' }>
  | Readonly<{ kind: 'fsus-invalid' }>
  | Readonly<{ kind: 'generic'; title?: string; bodyStart: number }>

export function normalizeDraftTitle(title: string) {
  // Match the server's String.Trim: separator categories and the remaining Unicode white-space controls.
  return title.replace(/^[\u0009-\u000d\u0085\p{Z}]+|[\u0009-\u000d\u0085\p{Z}]+$/gu, '')
}

export function utf8ByteLength(value: string): number {
  let bytes = 0
  for (let i = 0; i < value.length; i++) {
    const code = value.charCodeAt(i)
    if (code < 0x80) bytes += 1
    else if (code < 0x800) bytes += 2
    else if (code >= 0xd800 && code <= 0xdbff && i + 1 < value.length) {
      const next = value.charCodeAt(i + 1)
      if (next >= 0xdc00 && next <= 0xdfff) { bytes += 4; i++ }
      else bytes += 3
    } else bytes += 3
  }
  return bytes
}

export function validDraftTitle(title: string) {
  const name = normalizeDraftTitle(title)
  return name.length > 0 && utf8ByteLength(name) <= WireLimits.TitleBytes && !/[\x00-\x1f\x7f-\x9f]/.test(name)
}

export function validDraftBody(body: string) {
  if (body.length > 200_000 || body.includes('\0')) return false
  if (body.length * 3 <= WireLimits.BodyBytes) return true
  return utf8ByteLength(body) <= WireLimits.BodyBytes
}

function parseYamlTitleValue(raw: string): string | undefined {
  const trimmed = raw.trim()
  if (!trimmed) return undefined
  if (trimmed.length >= 2 && trimmed.startsWith('"') && trimmed.endsWith('"')) {
    try {
      const parsed: unknown = JSON.parse(trimmed)
      if (typeof parsed === 'string') return parsed
    } catch {
      return trimmed.slice(1, -1)
    }
  }
  if (trimmed.length >= 2 && trimmed.startsWith("'") && trimmed.endsWith("'")) {
    return trimmed.slice(1, -1).replace(/''/g, "'")
  }
  return trimmed
}

function inspectFrontmatter(text: string): FrontmatterResult {
  const open = frontmatterOpen.exec(text)
  if (!open) return { kind: 'none' }

  const scanLimit = Math.min(text.length, maxGenericFrontmatterCharacters)
  let offset = open[0].length
  let lineIndex = 0
  let hasKey = false
  let hasFsusKey = false
  let foundTitle: string | undefined

  while (offset < scanLimit) {
    let lineEnd = offset
    while (lineEnd < scanLimit && text[lineEnd] !== '\r' && text[lineEnd] !== '\n') lineEnd++
    const line = text.slice(offset, lineEnd)
    let nextOffset = lineEnd
    if (nextOffset < text.length) {
      if (text[nextOffset] === '\r' && text[nextOffset + 1] === '\n') nextOffset += 2
      else if (text[nextOffset] === '\r' || text[nextOffset] === '\n') nextOffset += 1
    }

    if (lineIndex === 0 && !/^[ \t]*[A-Za-z_][A-Za-z0-9_-]*[ \t]*:/.test(line)) return { kind: 'none' }

    if (/^---[ \t]*$/.test(line)) {
      if (hasFsusKey) return { kind: 'fsus-invalid' }
      if (!hasKey) return { kind: 'none' }
      return { kind: 'generic', title: foundTitle, bodyStart: nextOffset }
    }

    const trimmedStart = line.trimStart()
    if (trimmedStart !== '' && !trimmedStart.startsWith('#')) {
      if (/^(?:fsusFormat|fsusMetadataJson)[ \t]*:/i.test(trimmedStart)) hasFsusKey = true
      const indented = line.length !== trimmedStart.length
      if (!indented) {
        if (yamlKeyLine.test(line)) {
          hasKey = true
          if (foundTitle === undefined) {
            const titleMatch = yamlTitleLine.exec(line)
            if (titleMatch) foundTitle = parseYamlTitleValue(titleMatch[1])
          }
        } else if (!line.startsWith('-')) {
          return hasFsusKey ? { kind: 'fsus-invalid' } : { kind: 'none' }
        }
      }
    }

    offset = nextOffset
    lineIndex++
  }

  return hasFsusKey ? { kind: 'fsus-invalid' } : { kind: 'none' }
}

function extractLeadingHeading(markdown: string): string | undefined {
  const withoutBom = markdown.startsWith('\uFEFF') ? markdown.slice(1) : markdown
  const lines = withoutBom.split(/\r\n|\r|\n/)
  for (const line of lines) {
    const trimmed = line.trim()
    if (!trimmed) continue
    const match = markdownHeadingLine.exec(trimmed)
    return match ? match[1] : undefined
  }
  return undefined
}

function fileNameStem(fileName?: string): string | undefined {
  if (!fileName) return undefined
  const base = fileName.replace(/^.*[/\\]/, '').replace(/\.(?:md|markdown|txt)$/i, '')
  return base || undefined
}

function pickValidTitle(...candidates: readonly (string | undefined)[]): string {
  for (const candidate of candidates) {
    if (!candidate || invalidSurrogate.test(candidate)) continue
    const normalized = normalizeDraftTitle(candidate)
    if (validDraftTitle(normalized)) return normalized
  }
  return ''
}

export function suggestDraftMarkdownTitle(text: string, fileName?: string): string {
  if (exportedHeader.test(text.slice(0, headerBytes))) return ''
  const frontmatter = inspectFrontmatter(text)
  if (frontmatter.kind === 'fsus-invalid') return ''
  const body = frontmatter.kind === 'generic' ? text.slice(frontmatter.bodyStart) : text
  return pickValidTitle(
    frontmatter.kind === 'generic' ? frontmatter.title : undefined,
    extractLeadingHeading(body),
    fileNameStem(fileName),
  )
}

export async function readDraftMarkdownFile(file: File) {
  if (file.size > maxDraftMarkdownBytes)
    throw new Error('The Markdown file exceeds the draft size limit.')
  try {
    return new TextDecoder('utf-8', { fatal: true, ignoreBOM: true }).decode(await file.arrayBuffer())
  } catch {
    throw new Error('Choose a readable UTF-8 Markdown file.')
  }
}

export function parseDraftMarkdown(text: string, explicitTitle: string): DraftMarkdown {
  if (text.length > maxDraftMarkdownCharacters || invalidSurrogate.test(text))
    throw new Error('The Markdown source exceeds the size limit or contains invalid Unicode.')

  let body = text
  let title = normalizeDraftTitle(explicitTitle)
  const header = exportedHeader.exec(text.slice(0, headerBytes))
  if (header) {
    let exportedTitle: unknown
    try {
      exportedTitle = JSON.parse(header[1])
    } catch {
      throw new Error('The exported Markdown title is invalid.')
    }
    if (typeof exportedTitle !== 'string' || exportedTitle !== normalizeDraftTitle(exportedTitle) || BigInt(header[2]) > 9223372036854775807n)
      throw new Error('The exported Markdown header is invalid.')
    title = exportedTitle
    body = text.slice(header[0].length)
  } else {
    const frontmatter = inspectFrontmatter(text)
    if (frontmatter.kind === 'fsus-invalid') {
      throw new Error('Use plain Markdown or a Markdown file exported by FsusBlog v2.')
    }
    if (frontmatter.kind === 'generic') {
      if (!title && frontmatter.title) title = normalizeDraftTitle(frontmatter.title)
      body = text.slice(frontmatter.bodyStart).replace(/^(?:\r\n|\r|\n)+/, '')
    } else if (body.startsWith('\uFEFF')) {
      body = body.slice(1)
    }
  }

  if (!validDraftTitle(title) || invalidSurrogate.test(title))
    throw new Error('Enter a valid title for the draft.')
  if ((!header && !body.trim()) || !validDraftBody(body))
    throw new Error('Enter Markdown within the draft size limit without NUL characters.')
  return { title, body }
}
