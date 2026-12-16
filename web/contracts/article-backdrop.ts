import { encodeFrame } from './aeds.ts'
import { PodReader, PodWriter, ProtocolError, isNonZeroUuid } from './binary.ts'
import { FrameType, WireLayouts as layout, WireLimits } from './wire-constants.generated.ts'

export type BackdropTone = 'neutral' | 'academic-blue'

export interface DecodedBackdropPath {
  readonly d: string
  readonly opacityWeight: number
  readonly strokeOpacity: string | null
}

export interface DecodedBackdropPack {
  readonly version: number
  readonly tone: BackdropTone
  readonly intensity: number
  readonly intensityCss: string
  readonly mobileViewBox: readonly [number, number, number, number]
  readonly mobileViewBoxAttr: string
  readonly paths: readonly DecodedBackdropPath[]
  readonly subpathCount: number
  readonly cubicCount: number
}

export interface BackdropCubic {
  readonly c1x: number
  readonly c1y: number
  readonly c2x: number
  readonly c2y: number
  readonly x: number
  readonly y: number
}

export interface BackdropSubpath {
  readonly startX: number
  readonly startY: number
  readonly cubics: readonly BackdropCubic[]
}

export interface BackdropPackPathInput {
  readonly opacityWeight: number
  readonly subpaths: readonly BackdropSubpath[]
}

export interface BackdropPackInput {
  readonly tone: BackdropTone
  readonly intensity: number
  readonly mobileViewBox: readonly [number, number, number, number]
  readonly paths: readonly BackdropPackPathInput[]
}

export interface ArticleBackdropState {
  readonly articleId: number
  readonly revision: bigint
  readonly enabled: boolean
  readonly schemaVersion: number
  readonly sourceJson: string
  readonly bakedPack: Uint8Array
}

export interface ArticleBackdropCommand {
  readonly articleId: number
  readonly expectedRevision: bigint
  readonly commandId: string
  readonly enabled: boolean
  readonly schemaVersion: number
  readonly sourceJson: string
  readonly bakedPack: Uint8Array
}

const LOGICAL_WIDTH = 1600
const LOGICAL_HEIGHT = 1000
const QUANT_MIN_X = -160
const QUANT_SPAN_X = 1920
const QUANT_MIN_Y = -100
const QUANT_SPAN_Y = 1200

function failPack(reason: string): never {
  throw new ProtocolError(`Invalid backdrop pack: ${reason}`)
}

const asciiDecoder = new TextDecoder('ascii')
// Worst-case FBP1 v1 SVG ASCII size: <=256 subpaths * 16 B + <=420 cubics * 43 B = 22,156 B
const DECODE_ASCII_SCRATCH = new Uint8Array(24576)
const DECODE_PATH_STARTS = new Int32Array(128)
const DECODE_PATH_LENS = new Int32Array(128)
const DECODE_OPACITY_WEIGHTS = new Uint8Array(128)

const PERMILLE_LUT: readonly string[] = (() => {
  const lut = new Array<string>(256)
  for (let v = 0; v < 256; v++) {
    const permille = Math.floor((v * 1000 + 127) / 255)
    if (permille >= 1000) lut[v] = '1'
    else if (permille <= 0) lut[v] = '0'
    else {
      const d0 = Math.floor(permille / 100)
      const d1 = Math.floor(permille / 10) % 10
      const d2 = permille % 10
      if (d2 !== 0) lut[v] = `0.${d0}${d1}${d2}`
      else if (d1 !== 0) lut[v] = `0.${d0}${d1}`
      else lut[v] = `0.${d0}`
    }
  }
  return lut
})()

function writeTenthsAscii(buf: Uint8Array, pos: number, tenths: number): number {
  let abs = tenths
  if (abs < 0) {
    buf[pos++] = 45 // '-'
    abs = -abs
  }
  const whole = (abs / 10) | 0
  const frac = abs - whole * 10
  if (whole < 10) {
    buf[pos++] = 48 + whole
  } else if (whole < 100) {
    const d1 = (whole / 10) | 0
    buf[pos++] = 48 + d1
    buf[pos++] = 48 + (whole - d1 * 10)
  } else if (whole < 1000) {
    const d2 = (whole / 100) | 0
    const r = whole - d2 * 100
    const d1 = (r / 10) | 0
    buf[pos++] = 48 + d2
    buf[pos++] = 48 + d1
    buf[pos++] = 48 + (r - d1 * 10)
  } else {
    const d3 = (whole / 1000) | 0
    const r2 = whole - d3 * 1000
    const d2 = (r2 / 100) | 0
    const r1 = r2 - d2 * 100
    const d1 = (r1 / 10) | 0
    buf[pos++] = 48 + d3
    buf[pos++] = 48 + d2
    buf[pos++] = 48 + d1
    buf[pos++] = 48 + (r1 - d1 * 10)
  }
  if (frac !== 0) {
    buf[pos++] = 46 // '.'
    buf[pos++] = 48 + frac
  }
  return pos
}

function decodeQxTenths(qx: number): number {
  return (((qx * 19200 + 32767) / 65535) | 0) - 1600
}

function decodeQyTenths(qy: number): number {
  return (((qy * 12000 + 32767) / 65535) | 0) - 1000
}

function quantizeX(x: number): number {
  const clamped = Math.max(0, Math.min(1, (x - QUANT_MIN_X) / QUANT_SPAN_X))
  return Math.round(clamped * 65535)
}

function quantizeY(y: number): number {
  const clamped = Math.max(0, Math.min(1, (y - QUANT_MIN_Y) / QUANT_SPAN_Y))
  return Math.round(clamped * 65535)
}

function readU16Le(bytes: Uint8Array, off: number): number {
  return bytes[off] | (bytes[off + 1] << 8)
}

function readU32Le(bytes: Uint8Array, off: number): number {
  return (bytes[off] | (bytes[off + 1] << 8) | (bytes[off + 2] << 16) | (bytes[off + 3] << 24)) >>> 0
}

/**
 * Pure <0.5ms binary vector pack decoder (FBP1 v1).
 * Byte-for-byte parity with C++ contracts::validate_backdrop_pack / render_backdrop_svg_html.
 */
export function decodeBackdropPack(pack: Uint8Array): DecodedBackdropPack {
  if (pack.length < layout.ArticleBackdropPackHeaderSize || pack.length > WireLimits.ArticleBackdropPackBytes) {
    failPack('size out of range')
  }
  const magic = readU32Le(pack, 0)
  const version = pack[4]
  const toneByte = pack[5]
  const intensity = pack[6]
  const flags = pack[7]
  const mobileVx = readU16Le(pack, 8)
  const mobileVy = readU16Le(pack, 10)
  const mobileVw = readU16Le(pack, 12)
  const mobileVh = readU16Le(pack, 14)
  const pathCount = readU16Le(pack, 16)

  if (magic !== layout.ArticleBackdropPackMagic) failPack('magic')
  if (version !== layout.ArticleBackdropPackVersion) failPack('version')
  if (toneByte > 1) failPack('tone')
  if (intensity < 77) failPack('intensity')
  if (flags !== 0) failPack('flags')
  if (mobileVw < 80 || mobileVw > LOGICAL_WIDTH || mobileVx > LOGICAL_WIDTH - mobileVw) failPack('mobileViewBox X')
  if (mobileVh < 80 || mobileVh > LOGICAL_HEIGHT || mobileVy > LOGICAL_HEIGHT - mobileVh) failPack('mobileViewBox Y')
  if (pathCount < 1 || pathCount > 128) failPack('pathCount')

  let pos: number = layout.ArticleBackdropPackHeaderSize
  let subpathCount = 0
  let cubicCount = 0
  const scratch = DECODE_ASCII_SCRATCH
  const pathStarts = DECODE_PATH_STARTS
  const pathLens = DECODE_PATH_LENS
  const opacityWeights = DECODE_OPACITY_WEIGHTS
  let outPos = 0

  for (let pi = 0; pi < pathCount; pi++) {
    if (pos + 2 > pack.length) failPack('truncated path header')
    const opacityWeight = pack[pos]
    const subCount = pack[pos + 1]
    pos += 2
    if (opacityWeight < 1) failPack('opacityWeight')
    if (subCount < 1 || subCount > 64) failPack('subpathCount')
    subpathCount += subCount
    if (subpathCount > 256) failPack('total subpaths')

    opacityWeights[pi] = opacityWeight
    const pathStart = outPos
    for (let si = 0; si < subCount; si++) {
      if (pos + 6 > pack.length) failPack('truncated subpath header')
      const cCount = pack[pos] | (pack[pos + 1] << 8)
      const sx = pack[pos + 2] | (pack[pos + 3] << 8)
      const sy = pack[pos + 4] | (pack[pos + 5] << 8)
      pos += 6
      if (cCount < 1 || cCount > 256) failPack('cubicCount')
      cubicCount += cCount
      if (cubicCount > 420) failPack('total cubics')
      const needed = cCount * 12
      if (needed > pack.length - pos) failPack('truncated cubic coords')

      if (si > 0) scratch[outPos++] = 32 // ' '
      scratch[outPos++] = 77 // 'M'
      outPos = writeTenthsAscii(scratch, outPos, decodeQxTenths(sx))
      scratch[outPos++] = 32
      outPos = writeTenthsAscii(scratch, outPos, decodeQyTenths(sy))
      for (let ci = 0; ci < cCount; ci++) {
        const c1x = pack[pos] | (pack[pos + 1] << 8)
        const c1y = pack[pos + 2] | (pack[pos + 3] << 8)
        const c2x = pack[pos + 4] | (pack[pos + 5] << 8)
        const c2y = pack[pos + 6] | (pack[pos + 7] << 8)
        const ex = pack[pos + 8] | (pack[pos + 9] << 8)
        const ey = pack[pos + 10] | (pack[pos + 11] << 8)
        pos += 12
        scratch[outPos++] = 32 // ' '
        scratch[outPos++] = 67 // 'C'
        outPos = writeTenthsAscii(scratch, outPos, decodeQxTenths(c1x))
        scratch[outPos++] = 32
        outPos = writeTenthsAscii(scratch, outPos, decodeQyTenths(c1y))
        scratch[outPos++] = 32
        outPos = writeTenthsAscii(scratch, outPos, decodeQxTenths(c2x))
        scratch[outPos++] = 32
        outPos = writeTenthsAscii(scratch, outPos, decodeQyTenths(c2y))
        scratch[outPos++] = 32
        outPos = writeTenthsAscii(scratch, outPos, decodeQxTenths(ex))
        scratch[outPos++] = 32
        outPos = writeTenthsAscii(scratch, outPos, decodeQyTenths(ey))
      }
    }
    pathStarts[pi] = pathStart
    pathLens[pi] = outPos - pathStart
  }

  if (pos !== pack.length) failPack('trailing bytes')

  const joined = asciiDecoder.decode(scratch.subarray(0, outPos))
  const paths = new Array<DecodedBackdropPath>(pathCount)
  for (let pi = 0; pi < pathCount; pi++) {
    const start = pathStarts[pi]
    const opacityWeight = opacityWeights[pi]
    paths[pi] = {
      d: joined.slice(start, start + pathLens[pi]),
      opacityWeight,
      strokeOpacity: opacityWeight < 255 ? PERMILLE_LUT[opacityWeight] : null,
    }
  }

  return {
    version,
    tone: toneByte === 1 ? 'academic-blue' : 'neutral',
    intensity,
    intensityCss: PERMILLE_LUT[intensity],
    mobileViewBox: [mobileVx, mobileVy, mobileVw, mobileVh],
    mobileViewBoxAttr: `${mobileVx} ${mobileVy} ${mobileVw} ${mobileVh}`,
    paths,
    subpathCount,
    cubicCount,
  }
}

export function renderBackdropSvgHtml(pack: Uint8Array, hasCover = false): string {
  const decoded = decodeBackdropPack(pack)
  const pathsHtml = decoded.paths.map(path =>
    `<path d="${path.d}" vector-effect="non-scaling-stroke" stroke-linecap="butt" stroke-linejoin="miter"` +
    `${path.strokeOpacity !== null ? ` stroke-opacity="${path.strokeOpacity}"` : ''}/>`,
  ).join('')
  return `<div class="article-backdrop" data-fsus-article-backdrop data-backdrop-tone="${decoded.tone}" ` +
    `data-has-cover="${hasCover ? '1' : '0'}" style="--fsusblog-backdrop-intensity:${decoded.intensityCss}" aria-hidden="true">` +
    `<svg class="article-backdrop__svg" viewBox="0 0 1600 1000" data-desktop-viewbox="0 0 1600 1000" ` +
    `data-mobile-viewbox="${decoded.mobileViewBoxAttr}" preserveAspectRatio="xMidYMid slice" ` +
    `fill="none" stroke="currentColor" stroke-width="1" focusable="false">${pathsHtml}</svg></div>`
}

export function encodeBackdropPack(input: BackdropPackInput): Uint8Array {
  const toneByte = input.tone === 'academic-blue' ? 1 : 0
  const intensity = Math.max(77, Math.min(255, Math.round(input.intensity)))
  const [rawVx, rawVy, rawVw, rawVh] = input.mobileViewBox
  const mobileVw = Math.max(80, Math.min(LOGICAL_WIDTH, Math.round(rawVw)))
  const mobileVh = Math.max(80, Math.min(LOGICAL_HEIGHT, Math.round(rawVh)))
  const mobileVx = Math.max(0, Math.min(LOGICAL_WIDTH - mobileVw, Math.round(rawVx)))
  const mobileVy = Math.max(0, Math.min(LOGICAL_HEIGHT - mobileVh, Math.round(rawVy)))

  if (input.paths.length < 1 || input.paths.length > 128) failPack('pathCount')

  let totalBytes: number = layout.ArticleBackdropPackHeaderSize
  let totalSubpaths = 0
  let totalCubics = 0
  for (const path of input.paths) {
    if (path.subpaths.length < 1 || path.subpaths.length > 64) failPack('subpathCount')
    totalSubpaths += path.subpaths.length
    totalBytes += 2
    for (const sub of path.subpaths) {
      if (sub.cubics.length < 1 || sub.cubics.length > 256) failPack('cubicCount')
      totalCubics += sub.cubics.length
      totalBytes += 6 + sub.cubics.length * 12
    }
  }
  if (totalSubpaths > 256) failPack('total subpaths')
  if (totalCubics > 420) failPack('total cubics')
  if (totalBytes > WireLimits.ArticleBackdropPackBytes) {
    throw new ProtocolError(`Baked backdrop pack (${totalBytes} B) exceeds ${WireLimits.ArticleBackdropPackBytes} B limit.`)
  }

  const out = new Uint8Array(totalBytes)
  const view = new DataView(out.buffer)
  view.setUint32(0, layout.ArticleBackdropPackMagic, true)
  out[4] = layout.ArticleBackdropPackVersion
  out[5] = toneByte
  out[6] = intensity
  out[7] = 0
  view.setUint16(8, mobileVx, true)
  view.setUint16(10, mobileVy, true)
  view.setUint16(12, mobileVw, true)
  view.setUint16(14, mobileVh, true)
  view.setUint16(16, input.paths.length, true)

  let pos: number = layout.ArticleBackdropPackHeaderSize
  for (const path of input.paths) {
    out[pos++] = Math.max(1, Math.min(255, Math.round(path.opacityWeight)))
    out[pos++] = path.subpaths.length
    for (const sub of path.subpaths) {
      view.setUint16(pos, sub.cubics.length, true)
      view.setUint16(pos + 2, quantizeX(sub.startX), true)
      view.setUint16(pos + 4, quantizeY(sub.startY), true)
      pos += 6
      for (const c of sub.cubics) {
        view.setUint16(pos, quantizeX(c.c1x), true)
        view.setUint16(pos + 2, quantizeY(c.c1y), true)
        view.setUint16(pos + 4, quantizeX(c.c2x), true)
        view.setUint16(pos + 6, quantizeY(c.c2y), true)
        view.setUint16(pos + 8, quantizeX(c.x), true)
        view.setUint16(pos + 10, quantizeY(c.y), true)
        pos += 12
      }
    }
  }
  return out
}

export function decodeArticleBackdrop(payload: Uint8Array): ArticleBackdropState {
  const reader = new PodReader(payload)
  const articleId = reader.i32()
  const revision = reader.i64()
  const enabled = reader.bool()
  const schemaVersion = reader.i32()
  const sourceJson = reader.text(WireLimits.ArticleBackdropSourceBytes)
  const bakedPack = reader.bytes(WireLimits.ArticleBackdropPackBytes).slice()
  reader.finish()
  if (articleId <= 0 || revision <= 0n) throw new ProtocolError('Invalid ArticleBackdrop coordinates')
  if (enabled) {
    if (schemaVersion !== 1 || sourceJson.length < 2) throw new ProtocolError('Invalid ArticleBackdrop source')
    decodeBackdropPack(bakedPack)
  } else if (schemaVersion !== 0 || sourceJson.length !== 0 || bakedPack.length !== 0) {
    throw new ProtocolError('Disabled ArticleBackdrop must carry empty payloads')
  }
  return { articleId, revision, enabled, schemaVersion, sourceJson, bakedPack }
}

export function encodeArticleBackdropCommand(input: ArticleBackdropCommand): Uint8Array<ArrayBuffer> {
  if (input.articleId <= 0 || input.expectedRevision <= 0n || !isNonZeroUuid(input.commandId)) {
    throw new ProtocolError('Invalid ArticleBackdropCommand header')
  }
  if (input.enabled) {
    if (input.schemaVersion !== 1 || input.sourceJson.length < 2) {
      throw new ProtocolError('Invalid ArticleBackdropCommand source')
    }
    decodeBackdropPack(input.bakedPack)
  }
  const writer = new PodWriter(64 + (input.enabled ? input.sourceJson.length + input.bakedPack.length : 0))
  writer.i32(input.articleId)
  writer.i64(input.expectedRevision)
  writer.uuid(input.commandId)
  writer.bool(input.enabled)
  writer.i32(input.enabled ? input.schemaVersion : 0)
  writer.text(input.enabled ? input.sourceJson : '', WireLimits.ArticleBackdropSourceBytes)
  writer.bytes(input.enabled ? input.bakedPack : new Uint8Array(0))
  return encodeFrame(FrameType.ArticleBackdropCommand, writer.finish())
}
