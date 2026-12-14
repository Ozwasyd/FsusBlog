import type { BackdropTone } from '../../../contracts/article-backdrop.ts'

export const BACKDROP_SCHEMA_VERSION = 1 as const
export const BACKDROP_LOGICAL_WIDTH = 1600
export const BACKDROP_LOGICAL_HEIGHT = 1000
export const BACKDROP_MAX_GROUPS = 4
export const BACKDROP_MAX_BEAMS_PER_GROUP = 48
export const BACKDROP_MAX_TOTAL_BEAMS = 128
export const BACKDROP_MAX_SEGMENTS = 16
export const BACKDROP_MAX_ANCHORS = 32
export const BACKDROP_DEFAULT_MOBILE_VIEWBOX: readonly [number, number, number, number] = [1040, 120, 520, 420]

export type JoinMode = 'jump' | 'sharp' | 'smooth'
export type CoordFrame = 'screen' | 'spine'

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
  tone: BackdropTone
  intensity: number
  mobileViewBox: [number, number, number, number]
  tolerance: number
  groups: BeamGroup[]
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

export function createCleanStarterSource(): BackdropSource {
  return {
    schema_version: BACKDROP_SCHEMA_VERSION,
    tone: 'neutral',
    intensity: 1,
    mobileViewBox: [...BACKDROP_DEFAULT_MOBILE_VIEWBOX],
    tolerance: 0.45,
    groups: [createCleanStarterGroup(0)],
  }
}

export function cloneBackdropSource(src: BackdropSource): BackdropSource {
  return {
    schema_version: 1,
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
  }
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
  return { schema_version: 1, tone, intensity, mobileViewBox, tolerance, groups }
}
