import type { BackdropTone } from '../../../contracts/article-backdrop.ts'

export const BACKDROP_SCHEMA_VERSION = 1 as const
export const BACKDROP_LOGICAL_WIDTH = 1600
export const BACKDROP_LOGICAL_HEIGHT = 1000
export const BACKDROP_MAX_GROUPS = 4
export const BACKDROP_MAX_BEAMS_PER_GROUP = 48
export const BACKDROP_MAX_TOTAL_BEAMS = 128
export const BACKDROP_MAX_SEGMENTS = 16
export const BACKDROP_MAX_ANCHORS = 32
export const BACKDROP_MAX_SCULPT_OPS = 64
export const BACKDROP_MAX_SCULPT_STROKE_POINTS = 64
export const BACKDROP_DEFAULT_MOBILE_VIEWBOX: readonly [number, number, number, number] = [1040, 120, 520, 420]

export type JoinMode = 'jump' | 'sharp' | 'smooth'
export type CoordFrame = 'screen' | 'spine'
export type BackdropEditorMode = 'sculpt' | 'formula'
export type SculptSkeleton = 'dual-vertical' | 'dual-arc' | 'right-wing' | 'diagonal-rain'
export type SculptSpacing = 'even' | 'inner-dense' | 'outer-dense' | 'center-dense'
export type SculptFade = 'center-solid' | 'inner-fade' | 'outer-fade' | 'uniform'
export type SculptTool = 'push' | 'pinch' | 'fold' | 'slice' | 'ripple' | 'void'

export interface SculptPoint {
  x: number
  y: number
}

export type SculptOp =
  | {
      kind: 'push'
      points: SculptPoint[]
      radius: number
      strength: number
      mirror: boolean
    }
  | {
      kind: 'pinch'
      points: SculptPoint[]
      radius: number
      strength: number
      mirror: boolean
    }
  | {
      kind: 'fold'
      x1: number
      y1: number
      x2: number
      y2: number
      shiftX: number
      shiftY: number
      span: number
      reach: number
      mirror: boolean
    }
  | {
      kind: 'slice'
      x1: number
      y1: number
      x2: number
      y2: number
      shiftX: number
      shiftY: number
      gap: number
      reach: number
      mirror: boolean
    }
  | {
      kind: 'ripple'
      points: SculptPoint[]
      radius: number
      amplitude: number
      wavelength: number
      mirror: boolean
    }
  | {
      kind: 'void'
      points: SculptPoint[]
      radius: number
      mirror: boolean
    }

export interface SculptConfig {
  skeleton: SculptSkeleton
  linesPerWing: number
  wingWidth: number
  wingMargin: number
  spacing: SculptSpacing
  fade: SculptFade
  mirrorDefault: boolean
  ops: SculptOp[]
}

export interface AnchorPoint {
  x: number
  y: number
}

export interface SegmentBoundary {
  t: number
  join: JoinMode
  smoothDelta: number
}

export interface BackdropSegment {
  empty: boolean
  dx: string
  dy: string
  samples?: number
}

export interface BeamGroup {
  id: string
  label: string
  beamCount: number
  frame: CoordFrame
  opacityExpr: string
  anchors: AnchorPoint[]
  boundaries: SegmentBoundary[]
  segments: BackdropSegment[]
}

export interface BackdropSource {
  schema_version: 1
  mode?: BackdropEditorMode
  tone: BackdropTone
  intensity: number
  mobileViewBox: [number, number, number, number]
  tolerance: number
  groups: BeamGroup[]
  sculpt?: SculptConfig
}

export interface BackdropCompileError {
  readonly code:
    | 'INVALID_SOURCE'
    | 'SYNTAX_ERROR'
    | 'UNKNOWN_IDENT'
    | 'UNKNOWN_FUNC'
    | 'BAD_ARITY'
    | 'EXPR_TOO_COMPLEX'
    | 'DIV_BY_ZERO'
    | 'NON_FINITE_VALUE'
    | 'EMPTY_GEOMETRY'
    | 'BUDGET_EXCEEDED'
    | 'PACK_TOO_LARGE'
    | 'TIMEOUT'
  readonly message: string
  readonly groupId?: string
  readonly segmentIndex?: number
  readonly field?: 'dx' | 'dy' | 'opacityExpr'
  readonly column?: number
}

export interface BackdropCompileStats {
  readonly byteLength: number
  readonly maxBytes: number
  readonly pathCount: number
  readonly subpathCount: number
  readonly cubicCount: number
  readonly sampleCount: number
  readonly elapsedMs: number
}

export type BackdropCompileResult =
  | {
      readonly ok: true
      readonly bakedPack: Uint8Array
      readonly stats: BackdropCompileStats
    }
  | {
      readonly ok: false
      readonly error: BackdropCompileError
      readonly elapsedMs: number
    }

export function createDefaultAnchors(x = 220): AnchorPoint[] {
  return [
    { x, y: 40 },
    { x, y: 500 },
    { x, y: 960 },
  ]
}

export function createCleanStarterGroup(index = 0): BeamGroup {
  const x = index % 2 === 0 ? 220 : 1380
  return {
    id: `g${index + 1}`,
    label: `Group ${index + 1}`,
    beamCount: 7,
    frame: 'screen',
    opacityExpr: '1 - 0.65 * abs(v)',
    anchors: createDefaultAnchors(x),
    boundaries: [],
    segments: [
      {
        empty: false,
        dx: 'v * 90',
        dy: '0',
      },
    ],
  }
}

export function createDefaultSculptConfig(skeleton: SculptSkeleton = 'dual-vertical'): SculptConfig {
  return {
    skeleton,
    linesPerWing: 9,
    wingWidth: 185,
    wingMargin: 95,
    spacing: 'even',
    fade: 'center-solid',
    mirrorDefault: true,
    ops: [],
  }
}

export function createCleanSculptSource(skeleton: SculptSkeleton = 'dual-vertical'): BackdropSource {
  return {
    schema_version: BACKDROP_SCHEMA_VERSION,
    mode: 'sculpt',
    tone: 'neutral',
    intensity: 0.92,
    mobileViewBox: [...BACKDROP_DEFAULT_MOBILE_VIEWBOX],
    tolerance: 0.65,
    groups: [createCleanStarterGroup(0)],
    sculpt: createDefaultSculptConfig(skeleton),
  }
}

export function createCleanStarterSource(): BackdropSource {
  return {
    schema_version: BACKDROP_SCHEMA_VERSION,
    mode: 'formula',
    tone: 'neutral',
    intensity: 1,
    mobileViewBox: [...BACKDROP_DEFAULT_MOBILE_VIEWBOX],
    tolerance: 0.45,
    groups: [createCleanStarterGroup(0)],
  }
}

export function cloneSculptOp(op: SculptOp): SculptOp {
  switch (op.kind) {
    case 'push':
      return { kind: 'push', points: op.points.map(p => ({ x: p.x, y: p.y })), radius: op.radius, strength: op.strength, mirror: op.mirror }
    case 'pinch':
      return { kind: 'pinch', points: op.points.map(p => ({ x: p.x, y: p.y })), radius: op.radius, strength: op.strength, mirror: op.mirror }
    case 'fold':
      return { kind: 'fold', x1: op.x1, y1: op.y1, x2: op.x2, y2: op.y2, shiftX: op.shiftX, shiftY: op.shiftY, span: op.span, reach: op.reach, mirror: op.mirror }
    case 'slice':
      return { kind: 'slice', x1: op.x1, y1: op.y1, x2: op.x2, y2: op.y2, shiftX: op.shiftX, shiftY: op.shiftY, gap: op.gap, reach: op.reach, mirror: op.mirror }
    case 'ripple':
      return { kind: 'ripple', points: op.points.map(p => ({ x: p.x, y: p.y })), radius: op.radius, amplitude: op.amplitude, wavelength: op.wavelength, mirror: op.mirror }
    case 'void':
      return { kind: 'void', points: op.points.map(p => ({ x: p.x, y: p.y })), radius: op.radius, mirror: op.mirror }
  }
}

export function cloneSculptConfig(cfg: SculptConfig): SculptConfig {
  return {
    skeleton: cfg.skeleton,
    linesPerWing: cfg.linesPerWing,
    wingWidth: cfg.wingWidth,
    wingMargin: cfg.wingMargin,
    spacing: cfg.spacing,
    fade: cfg.fade,
    mirrorDefault: cfg.mirrorDefault,
    ops: cfg.ops.map(cloneSculptOp),
  }
}

export function cloneBackdropSource(src: BackdropSource): BackdropSource {
  return {
    schema_version: 1,
    ...(src.mode ? { mode: src.mode } : {}),
    tone: src.tone,
    intensity: src.intensity,
    mobileViewBox: [src.mobileViewBox[0], src.mobileViewBox[1], src.mobileViewBox[2], src.mobileViewBox[3]],
    tolerance: src.tolerance,
    groups: src.groups.map(g => ({
      id: g.id,
      label: g.label,
      beamCount: g.beamCount,
      frame: g.frame,
      opacityExpr: g.opacityExpr,
      anchors: g.anchors.map(a => ({ x: a.x, y: a.y })),
      boundaries: g.boundaries.map(b => ({ t: b.t, join: b.join, smoothDelta: b.smoothDelta })),
      segments: g.segments.map(s => ({ empty: s.empty, dx: s.dx, dy: s.dy, ...(s.samples !== undefined ? { samples: s.samples } : {}) })),
    })),
    ...(src.sculpt ? { sculpt: cloneSculptConfig(src.sculpt) } : {}),
  }
}

function clampNum(v: unknown, lo: number, hi: number, fallback: number): number {
  if (typeof v !== 'number' || !Number.isFinite(v)) return fallback
  return v < lo ? lo : v > hi ? hi : v
}

function normalizeSculptPoints(raw: unknown): SculptPoint[] | null {
  if (!Array.isArray(raw) || raw.length === 0 || raw.length > BACKDROP_MAX_SCULPT_STROKE_POINTS) return null
  const pts: SculptPoint[] = []
  for (const item of raw) {
    if (!item || typeof item !== 'object' || Array.isArray(item)) return null
    const p = item as Record<string, unknown>
    if (typeof p.x !== 'number' || !Number.isFinite(p.x) || typeof p.y !== 'number' || !Number.isFinite(p.y)) return null
    pts.push({
      x: Math.round(clampNum(p.x, -160, 1760, 0) * 10) / 10,
      y: Math.round(clampNum(p.y, -100, 1100, 0) * 10) / 10,
    })
  }
  return pts
}

function normalizeSculptOp(raw: unknown): SculptOp | null {
  if (!raw || typeof raw !== 'object' || Array.isArray(raw)) return null
  const o = raw as Record<string, unknown>
  const mirror = Boolean(o.mirror)
  switch (o.kind) {
    case 'push': {
      const points = normalizeSculptPoints(o.points)
      if (!points || points.length < 2) return null
      return {
        kind: 'push',
        points,
        radius: Math.round(clampNum(o.radius, 30, 360, 130)),
        strength: Math.round(clampNum(o.strength, 0.1, 1.5, 0.75) * 100) / 100,
        mirror,
      }
    }
    case 'pinch': {
      const points = normalizeSculptPoints(o.points)
      if (!points) return null
      return {
        kind: 'pinch',
        points,
        radius: Math.round(clampNum(o.radius, 30, 360, 140)),
        strength: Math.round(clampNum(o.strength, -1.2, 1.2, 0.7) * 100) / 100,
        mirror,
      }
    }
    case 'fold': {
      if (
        typeof o.x1 !== 'number' || !Number.isFinite(o.x1) ||
        typeof o.y1 !== 'number' || !Number.isFinite(o.y1) ||
        typeof o.x2 !== 'number' || !Number.isFinite(o.x2) ||
        typeof o.y2 !== 'number' || !Number.isFinite(o.y2)
      ) return null
      return {
        kind: 'fold',
        x1: Math.round(clampNum(o.x1, -160, 1760, 0) * 10) / 10,
        y1: Math.round(clampNum(o.y1, -100, 1100, 0) * 10) / 10,
        x2: Math.round(clampNum(o.x2, -160, 1760, 0) * 10) / 10,
        y2: Math.round(clampNum(o.y2, -100, 1100, 0) * 10) / 10,
        shiftX: Math.round(clampNum(o.shiftX, -220, 220, 60) * 10) / 10,
        shiftY: Math.round(clampNum(o.shiftY, -120, 120, 0) * 10) / 10,
        span: Math.round(clampNum(o.span, 50, 420, 170)),
        reach: Math.round(clampNum(o.reach, 40, 460, 160)),
        mirror,
      }
    }
    case 'slice': {
      if (
        typeof o.x1 !== 'number' || !Number.isFinite(o.x1) ||
        typeof o.y1 !== 'number' || !Number.isFinite(o.y1) ||
        typeof o.x2 !== 'number' || !Number.isFinite(o.x2) ||
        typeof o.y2 !== 'number' || !Number.isFinite(o.y2)
      ) return null
      return {
        kind: 'slice',
        x1: Math.round(clampNum(o.x1, -160, 1760, 0) * 10) / 10,
        y1: Math.round(clampNum(o.y1, -100, 1100, 0) * 10) / 10,
        x2: Math.round(clampNum(o.x2, -160, 1760, 0) * 10) / 10,
        y2: Math.round(clampNum(o.y2, -100, 1100, 0) * 10) / 10,
        shiftX: Math.round(clampNum(o.shiftX, -220, 220, 56) * 10) / 10,
        shiftY: Math.round(clampNum(o.shiftY, -120, 120, 0) * 10) / 10,
        gap: Math.round(clampNum(o.gap, 0, 48, 16)),
        reach: Math.round(clampNum(o.reach, 40, 460, 160)),
        mirror,
      }
    }
    case 'ripple': {
      const points = normalizeSculptPoints(o.points)
      if (!points) return null
      return {
        kind: 'ripple',
        points,
        radius: Math.round(clampNum(o.radius, 35, 340, 130)),
        amplitude: Math.round(clampNum(o.amplitude, 4, 80, 24) * 10) / 10,
        wavelength: Math.round(clampNum(o.wavelength, 36, 260, 110)),
        mirror,
      }
    }
    case 'void': {
      const points = normalizeSculptPoints(o.points)
      if (!points) return null
      return {
        kind: 'void',
        points,
        radius: Math.round(clampNum(o.radius, 20, 240, 72)),
        mirror,
      }
    }
    default:
      return null
  }
}

export function normalizeSculptConfig(raw: unknown): SculptConfig | null {
  if (!raw || typeof raw !== 'object' || Array.isArray(raw)) return null
  const o = raw as Record<string, unknown>
  const skeleton: SculptSkeleton =
    o.skeleton === 'dual-arc' || o.skeleton === 'right-wing' || o.skeleton === 'diagonal-rain'
      ? o.skeleton
      : 'dual-vertical'
  const spacing: SculptSpacing =
    o.spacing === 'inner-dense' || o.spacing === 'outer-dense' || o.spacing === 'center-dense'
      ? o.spacing
      : 'even'
  const fade: SculptFade =
    o.fade === 'inner-fade' || o.fade === 'outer-fade' || o.fade === 'uniform'
      ? o.fade
      : 'center-solid'
  const linesPerWing = Math.round(clampNum(o.linesPerWing, 3, 24, 9))
  const wingWidth = Math.round(clampNum(o.wingWidth, 60, 320, 185))
  const wingMargin = Math.round(clampNum(o.wingMargin, 30, 260, 95))
  const mirrorDefault = o.mirrorDefault === undefined ? true : Boolean(o.mirrorDefault)
  const rawOps = Array.isArray(o.ops) ? o.ops : []
  const ops: SculptOp[] = []
  for (let i = 0; i < Math.min(rawOps.length, BACKDROP_MAX_SCULPT_OPS); i++) {
    const normalized = normalizeSculptOp(rawOps[i])
    if (normalized) ops.push(normalized)
  }
  return { skeleton, linesPerWing, wingWidth, wingMargin, spacing, fade, mirrorDefault, ops }
}

export function normalizeBackdropSource(raw: unknown): BackdropSource | null {
  if (!raw || typeof raw !== 'object' || Array.isArray(raw)) return null
  const o = raw as Record<string, unknown>
  if (o.schema_version !== 1) return null
  const tone: BackdropTone = o.tone === 'academic-blue' ? 'academic-blue' : o.tone === 'neutral' ? 'neutral' : 'neutral'
  const intensity = typeof o.intensity === 'number' && Number.isFinite(o.intensity)
    ? Math.max(0.3, Math.min(1, o.intensity))
    : 1
  const tolerance = typeof o.tolerance === 'number' && Number.isFinite(o.tolerance)
    ? Math.max(0.2, Math.min(4, o.tolerance))
    : 0.45
  let mobileViewBox: [number, number, number, number] = [...BACKDROP_DEFAULT_MOBILE_VIEWBOX]
  if (Array.isArray(o.mobileViewBox) && o.mobileViewBox.length === 4 &&
      o.mobileViewBox.every(v => typeof v === 'number' && Number.isFinite(v))) {
    const vw = Math.max(80, Math.min(BACKDROP_LOGICAL_WIDTH, Math.round(o.mobileViewBox[2] as number)))
    const vh = Math.max(80, Math.min(BACKDROP_LOGICAL_HEIGHT, Math.round(o.mobileViewBox[3] as number)))
    const vx = Math.max(0, Math.min(BACKDROP_LOGICAL_WIDTH - vw, Math.round(o.mobileViewBox[0] as number)))
    const vy = Math.max(0, Math.min(BACKDROP_LOGICAL_HEIGHT - vh, Math.round(o.mobileViewBox[1] as number)))
    mobileViewBox = [vx, vy, vw, vh]
  }
  const mode: BackdropEditorMode | undefined =
    o.mode === 'sculpt' ? 'sculpt' : o.mode === 'formula' ? 'formula' : undefined
  const sculpt = o.sculpt !== undefined ? normalizeSculptConfig(o.sculpt) : null
  if (mode === 'sculpt') {
    const effectiveSculpt = sculpt ?? createDefaultSculptConfig()
    const fallbackGroups = Array.isArray(o.groups) && o.groups.length >= 1 && o.groups.length <= BACKDROP_MAX_GROUPS
      ? o.groups
      : [createCleanStarterGroup(0)]
    const normalizedGroups: BeamGroup[] = []
    for (let gi = 0; gi < fallbackGroups.length; gi++) {
      const gRaw = fallbackGroups[gi]
      if (!gRaw || typeof gRaw !== 'object' || Array.isArray(gRaw)) continue
      const gr = gRaw as Record<string, unknown>
      if (!Array.isArray(gr.anchors) || gr.anchors.length < 2 || !Array.isArray(gr.segments) || gr.segments.length < 1) continue
      const candidate = normalizeBackdropSource({ schema_version: 1, tone, intensity, mobileViewBox, tolerance, groups: [gRaw] })
      if (candidate) normalizedGroups.push(candidate.groups[0])
    }
    return {
      schema_version: 1,
      mode: 'sculpt',
      tone,
      intensity,
      mobileViewBox,
      tolerance,
      groups: normalizedGroups.length > 0 ? normalizedGroups : [createCleanStarterGroup(0)],
      sculpt: effectiveSculpt,
    }
  }
  if (!Array.isArray(o.groups) || o.groups.length < 1 || o.groups.length > BACKDROP_MAX_GROUPS) return null
  const groups: BeamGroup[] = []
  for (let gi = 0; gi < o.groups.length; gi++) {
    const gRaw = o.groups[gi]
    if (!gRaw || typeof gRaw !== 'object' || Array.isArray(gRaw)) return null
    const gr = gRaw as Record<string, unknown>
    const id = typeof gr.id === 'string' && gr.id.trim() ? gr.id.trim().slice(0, 32) : `g${gi + 1}`
    const label = typeof gr.label === 'string' && gr.label.trim() ? gr.label.trim().slice(0, 48) : `Group ${gi + 1}`
    const beamCount = typeof gr.beamCount === 'number' && Number.isInteger(gr.beamCount)
      ? Math.max(1, Math.min(BACKDROP_MAX_BEAMS_PER_GROUP, gr.beamCount))
      : 7
    const frame: CoordFrame = gr.frame === 'spine' ? 'spine' : 'screen'
    const opacityExpr = typeof gr.opacityExpr === 'string' ? gr.opacityExpr : '1'
    if (!Array.isArray(gr.anchors) || gr.anchors.length < 2 || gr.anchors.length > BACKDROP_MAX_ANCHORS) return null
    const anchors: AnchorPoint[] = []
    for (const pt of gr.anchors) {
      if (!pt || typeof pt !== 'object' || Array.isArray(pt)) return null
      const p = pt as Record<string, unknown>
      if (typeof p.x !== 'number' || !Number.isFinite(p.x) || typeof p.y !== 'number' || !Number.isFinite(p.y)) return null
      anchors.push({
        x: Math.max(-160, Math.min(1760, p.x)),
        y: Math.max(-100, Math.min(1100, p.y)),
      })
    }
    if (!Array.isArray(gr.segments) || gr.segments.length < 1 || gr.segments.length > BACKDROP_MAX_SEGMENTS) return null
    const segments: BackdropSegment[] = []
    for (const sRaw of gr.segments) {
      if (!sRaw || typeof sRaw !== 'object' || Array.isArray(sRaw)) return null
      const sr = sRaw as Record<string, unknown>
      const empty = Boolean(sr.empty)
      const dx = typeof sr.dx === 'string' ? sr.dx : '0'
      const dy = typeof sr.dy === 'string' ? sr.dy : '0'
      const samples = typeof sr.samples === 'number' && Number.isInteger(sr.samples)
        ? Math.max(2, Math.min(4096, sr.samples))
        : undefined
      segments.push({ empty, dx, dy, ...(samples !== undefined ? { samples } : {}) })
    }
    const rawBounds = Array.isArray(gr.boundaries) ? gr.boundaries : []
    if (rawBounds.length !== segments.length - 1) return null
    const boundaries: SegmentBoundary[] = []
    let prevT = 0
    for (const bRaw of rawBounds) {
      if (!bRaw || typeof bRaw !== 'object' || Array.isArray(bRaw)) return null
      const br = bRaw as Record<string, unknown>
      if (typeof br.t !== 'number' || !Number.isFinite(br.t) || br.t <= prevT + 0.005 || br.t >= 0.995) return null
      const join: JoinMode = br.join === 'jump' || br.join === 'sharp' || br.join === 'smooth' ? br.join : 'sharp'
      const smoothDelta = typeof br.smoothDelta === 'number' && Number.isFinite(br.smoothDelta)
        ? Math.max(0.005, Math.min(0.25, br.smoothDelta))
        : 0.04
      boundaries.push({ t: br.t, join, smoothDelta })
      prevT = br.t
    }
    groups.push({ id, label, beamCount, frame, opacityExpr, anchors, boundaries, segments })
  }
  return {
    schema_version: 1,
    ...(mode ? { mode } : {}),
    tone,
    intensity,
    mobileViewBox,
    tolerance,
    groups,
    ...(sculpt ? { sculpt } : {}),
  }
}
