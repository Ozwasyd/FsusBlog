import {
  BACKDROP_LOGICAL_HEIGHT,
  BACKDROP_LOGICAL_WIDTH,
  BACKDROP_MAX_SCULPT_STROKE_POINTS,
  type SculptConfig,
  type SculptFade,
  type SculptOp,
  type SculptPoint,
  type SculptSpacing,
} from './types.ts'

export interface SculptVertex {
  x: number
  y: number
  corner?: boolean
}

export interface SculptBeam {
  readonly opacityWeight: number
  readonly chains: SculptVertex[][]
}

export interface SculptPreviewPath {
  readonly d: string
  readonly strokeOpacity: number
}

const SAFE_X_MIN = -152
const SAFE_X_MAX = BACKDROP_LOGICAL_WIDTH + 152
const SAFE_Y_MIN = -92
const SAFE_Y_MAX = BACKDROP_LOGICAL_HEIGHT + 92
const BASE_SAMPLES = 96

function clamp(v: number, lo: number, hi: number): number {
  return v < lo ? lo : v > hi ? hi : v
}

function clampX(x: number): number {
  return clamp(x, SAFE_X_MIN, SAFE_X_MAX)
}

function clampY(y: number): number {
  return clamp(y, SAFE_Y_MIN, SAFE_Y_MAX)
}

/** C^2 quintic smoothstep falloff: 1 at d=0, 0 at d>=radius, zero 1st & 2nd derivatives at both ends. */
function quinticFalloff(dist: number, radius: number): number {
  if (dist >= radius || radius <= 1e-6) return 0
  const q = 1 - dist / radius
  return q * q * q * (q * (q * 6 - 15) + 10)
}

function remapSpacing(w: number, spacing: SculptSpacing): number {
  const c = clamp(w, 0, 1)
  switch (spacing) {
    case 'inner-dense':
      return Math.pow(c, 1.65)
    case 'outer-dense':
      return 1 - Math.pow(1 - c, 1.65)
    case 'center-dense': {
      const signed = 2 * c - 1
      return 0.5 + 0.5 * Math.sign(signed) * Math.pow(Math.abs(signed), 1.65)
    }
    case 'even':
    default:
      return c
  }
}

function computeFadeWeight(w: number, fade: SculptFade): number {
  const c = clamp(w, 0, 1)
  switch (fade) {
    case 'inner-fade':
      return 0.24 + 0.76 * c
    case 'outer-fade':
      return 0.24 + 0.76 * (1 - c)
    case 'uniform':
      return 0.85
    case 'center-solid':
    default:
      return 0.34 + 0.66 * (1 - Math.abs(2 * c - 1))
  }
}

function distToSegmentSq(px: number, py: number, ax: number, ay: number, bx: number, by: number): number {
  const abx = bx - ax
  const aby = by - ay
  const lenSq = abx * abx + aby * aby
  if (lenSq <= 1e-9) {
    const dx = px - ax
    const dy = py - ay
    return dx * dx + dy * dy
  }
  const t = clamp(((px - ax) * abx + (py - ay) * aby) / lenSq, 0, 1)
  const qx = ax + abx * t
  const qy = ay + aby * t
  const dx = px - qx
  const dy = py - qy
  return dx * dx + dy * dy
}

function distToPolyline(px: number, py: number, pts: readonly SculptPoint[]): number {
  if (pts.length === 0) return Infinity
  if (pts.length === 1) return Math.hypot(px - pts[0].x, py - pts[0].y)
  let bestSq = Infinity
  for (let i = 0; i < pts.length - 1; i++) {
    const dSq = distToSegmentSq(px, py, pts[i].x, pts[i].y, pts[i + 1].x, pts[i + 1].y)
    if (dSq < bestSq) bestSq = dSq
  }
  return Math.sqrt(bestSq)
}

function polylineBounds(pts: readonly SculptPoint[], pad: number) {
  let minX = Infinity
  let maxX = -Infinity
  let minY = Infinity
  let maxY = -Infinity
  for (const p of pts) {
    if (p.x < minX) minX = p.x
    if (p.x > maxX) maxX = p.x
    if (p.y < minY) minY = p.y
    if (p.y > maxY) maxY = p.y
  }
  return { minX: minX - pad, maxX: maxX + pad, minY: minY - pad, maxY: maxY + pad }
}

/** Generate base wing hairlines in logical 1600x1000 space. */
function generateBaseBeams(cfg: SculptConfig): SculptBeam[] {
  const count = clamp(Math.round(cfg.linesPerWing), 3, 24)
  const wingWidth = clamp(cfg.wingWidth, 60, 320)
  const wingMargin = clamp(cfg.wingMargin, 30, 260)
  const leftCenterX = clamp(wingMargin + wingWidth * 0.5, 50, 385)
  const rightCenterX = BACKDROP_LOGICAL_WIDTH - leftCenterX

  const wings: Array<{ side: -1 | 1; centerX: number }> =
    cfg.skeleton === 'right-wing'
      ? [{ side: 1, centerX: rightCenterX }]
      : [
          { side: -1, centerX: leftCenterX },
          { side: 1, centerX: rightCenterX },
        ]

  const beams: SculptBeam[] = []
  for (const wing of wings) {
    for (let i = 0; i < count; i++) {
      // w = 0 closest to center reading column, w = 1 closest to outer viewport edge
      const rawW = count > 1 ? i / (count - 1) : 0.5
      const w = remapSpacing(rawW, cfg.spacing)
      const opacityWeight = computeFadeWeight(rawW, cfg.fade)
      const baseX = wing.centerX + wing.side * (w - 0.5) * wingWidth

      const pts: SculptVertex[] = new Array(BASE_SAMPLES + 1)
      for (let k = 0; k <= BASE_SAMPLES; k++) {
        const t = k / BASE_SAMPLES
        const y = 16 + t * (BACKDROP_LOGICAL_HEIGHT - 32)
        let x = baseX
        if (cfg.skeleton === 'dual-arc') {
          const bow = Math.sin(t * Math.PI) * (46 + 34 * w)
          x = baseX + wing.side * bow - wing.side * 24
        } else if (cfg.skeleton === 'diagonal-rain') {
          const slant = (t - 0.5) * (135 + 30 * w)
          x = baseX + wing.side * slant
        }
        pts[k] = { x: clampX(x), y: clampY(y) }
      }
      beams.push({ opacityWeight, chains: [pts] })
    }
  }
  return beams
}

/** Reflect an operation horizontally across canvas center x = 800. */
export function mirrorSculptOp(op: SculptOp): SculptOp {
  const mx = (x: number) => BACKDROP_LOGICAL_WIDTH - x
  switch (op.kind) {
    case 'push':
      return { ...op, mirror: false, points: op.points.map(p => ({ x: mx(p.x), y: p.y })) }
    case 'pinch':
      return { ...op, mirror: false, points: op.points.map(p => ({ x: mx(p.x), y: p.y })) }
    case 'fold':
      return {
        ...op,
        mirror: false,
        x1: mx(op.x1),
        y1: op.y1,
        x2: mx(op.x2),
        y2: op.y2,
        shiftX: -op.shiftX,
      }
    case 'slice':
      return {
        ...op,
        mirror: false,
        x1: mx(op.x1),
        y1: op.y1,
        x2: mx(op.x2),
        y2: op.y2,
        shiftX: -op.shiftX,
      }
    case 'ripple':
      return { ...op, mirror: false, points: op.points.map(p => ({ x: mx(p.x), y: p.y })) }
    case 'void':
      return { ...op, mirror: false, points: op.points.map(p => ({ x: mx(p.x), y: p.y })) }
  }
}

function applyPush(beams: SculptBeam[], op: Extract<SculptOp, { kind: 'push' }>): void {
  if (op.points.length < 2) return
  const r = clamp(op.radius, 30, 360)
  const strength = clamp(op.strength, 0.1, 1.5)
  const bounds = polylineBounds(op.points, r + 40)

  // Expand stroke into smooth sub-steps so fast pointer swipes never leave lumpy steps
  const steps: Array<{ cx: number; cy: number; dx: number; dy: number }> = []
  const maxStep = Math.max(8, r * 0.22)
  for (let i = 0; i < op.points.length - 1; i++) {
    const a = op.points[i]
    const b = op.points[i + 1]
    const dx = b.x - a.x
    const dy = b.y - a.y
    const dist = Math.hypot(dx, dy)
    if (dist < 0.5) continue
    const nSub = Math.max(1, Math.min(12, Math.ceil(dist / maxStep)))
    const sdx = (dx / nSub) * strength * 0.72
    const sdy = (dy / nSub) * strength * 0.72
    for (let s = 0; s < nSub; s++) {
      const f = (s + 0.5) / nSub
      steps.push({ cx: a.x + dx * f, cy: a.y + dy * f, dx: sdx, dy: sdy })
    }
  }
  if (steps.length === 0) return

  for (const beam of beams) {
    for (const chain of beam.chains) {
      for (let i = 0; i < chain.length; i++) {
        const pt = chain[i]
        if (pt.x < bounds.minX || pt.x > bounds.maxX || pt.y < bounds.minY || pt.y > bounds.maxY) continue
        let x = pt.x
        let y = pt.y
        for (let s = 0; s < steps.length; s++) {
          const st = steps[s]
          const rx = x - st.cx
          if (rx > r || rx < -r) continue
          const ry = y - st.cy
          if (ry > r || ry < -r) continue
          const dist = Math.hypot(rx, ry)
          const w = quinticFalloff(dist, r)
          if (w > 0) {
            x += st.dx * w
            y += st.dy * w
          }
        }
        pt.x = clampX(x)
        pt.y = clampY(y)
      }
    }
  }
}

function applyPinch(beams: SculptBeam[], op: Extract<SculptOp, { kind: 'pinch' }>): void {
  if (op.points.length === 0) return
  const r = clamp(op.radius, 30, 360)
  const strength = clamp(op.strength, -1.2, 1.2)
  if (Math.abs(strength) < 1e-4) return
  const bounds = polylineBounds(op.points, r + 20)

  // Normalize per-sample weight when dragging so slow strokes stay calm and never collapse
  const perSampleScale = op.points.length === 1 ? 1 : clamp(2.4 / Math.sqrt(op.points.length), 0.22, 0.85)
  const factor = strength * 0.42 * perSampleScale

  for (const beam of beams) {
    for (const chain of beam.chains) {
      for (let i = 0; i < chain.length; i++) {
        const pt = chain[i]
        if (pt.x < bounds.minX || pt.x > bounds.maxX || pt.y < bounds.minY || pt.y > bounds.maxY) continue
        let x = pt.x
        let y = pt.y
        for (let k = 0; k < op.points.length; k++) {
          const c = op.points[k]
          const dx = c.x - x
          if (dx > r || dx < -r) continue
          const dy = c.y - y
          if (dy > r || dy < -r) continue
          const dist = Math.hypot(dx, dy)
          if (dist >= r || dist < 1e-4) continue
          const w = quinticFalloff(dist, r)
          if (factor > 0) {
            // Bounded pinch toward stroke center (strictly < 1, zero self-intersection)
            const pull = clamp(factor * w, 0, 0.52)
            x += dx * pull
            y += dy * pull * 0.45
          } else {
            // Smooth spread outward away from stroke center
            const pushDist = (-factor) * w * (r - dist) * 0.62
            x -= (dx / dist) * pushDist
            y -= (dy / dist) * pushDist * 0.45
          }
        }
        pt.x = clampX(x)
        pt.y = clampY(y)
      }
    }
  }
}

interface CutLineFrame {
  readonly x1: number
  readonly y1: number
  readonly ux: number
  readonly uy: number
  readonly nx: number
  readonly ny: number
  readonly len: number
  readonly wingSide: -1 | 0 | 1
}

function buildCutLineFrame(x1: number, y1: number, x2: number, y2: number): CutLineFrame | null {
  const dx = x2 - x1
  const dy = y2 - y1
  const len = Math.hypot(dx, dy)
  if (len < 6) return null
  const ux = dx / len
  const uy = dy / len
  let nx = -uy
  let ny = ux
  // Orient normal downward (or rightward when vertical) so "after" side is consistent
  if (ny < -1e-6 || (Math.abs(ny) <= 1e-6 && nx < 0)) {
    nx = -nx
    ny = -ny
  }
  const midX = BACKDROP_LOGICAL_WIDTH * 0.5
  let wingSide: -1 | 0 | 1 = 0
  if (Math.max(x1, x2) < midX - 20) wingSide = -1
  else if (Math.min(x1, x2) > midX + 20) wingSide = 1
  return { x1, y1, ux, uy, nx, ny, len, wingSide }
}

function wingAllowed(x: number, wingSide: -1 | 0 | 1): boolean {
  if (wingSide === 0) return true
  const midX = BACKDROP_LOGICAL_WIDTH * 0.5
  return wingSide === -1 ? x <= midX : x >= midX
}

function lateralWeight(proj: number, len: number, reach: number): number {
  if (proj >= 0 && proj <= len) return 1
  const beyond = proj < 0 ? -proj : proj - len
  return quinticFalloff(beyond, reach)
}

function applyFold(beams: SculptBeam[], op: Extract<SculptOp, { kind: 'fold' }>): void {
  const frame = buildCutLineFrame(op.x1, op.y1, op.x2, op.y2)
  if (!frame) return
  const span = clamp(op.span, 50, 420)
  const reach = clamp(op.reach, 40, 460)
  const signedDist = (x: number, y: number) => (x - frame.x1) * frame.nx + (y - frame.y1) * frame.ny
  const projOf = (x: number, y: number) => (x - frame.x1) * frame.ux + (y - frame.y1) * frame.uy

  for (const beam of beams) {
    for (let ci = 0; ci < beam.chains.length; ci++) {
      const chain = beam.chains[ci]
      if (chain.length < 2) continue

      // Step 1: Insert exact C^0 corner vertices where any segment crosses s = 0 in the active band
      const withCorners: SculptVertex[] = [chain[0]]
      for (let i = 0; i < chain.length - 1; i++) {
        const a = chain[i]
        const b = chain[i + 1]
        const sa = signedDist(a.x, a.y)
        const sb = signedDist(b.x, b.y)
        if ((sa < -1e-4 && sb > 1e-4) || (sa > 1e-4 && sb < -1e-4)) {
          const frac = -sa / (sb - sa)
          const ix = a.x + (b.x - a.x) * frac
          const iy = a.y + (b.y - a.y) * frac
          if (wingAllowed(ix, frame.wingSide) && lateralWeight(projOf(ix, iy), frame.len, reach) > 0.05) {
            withCorners.push({ x: ix, y: iy, corner: true })
          }
        }
        withCorners.push(b)
      }

      // Step 2: Deflect vertices on the s > 0 side with sin(pi/2 * r) ramp (sharp nonzero slope at s=0+, smooth settle at s=span)
      for (let i = 0; i < withCorners.length; i++) {
        const pt = withCorners[i]
        if (!wingAllowed(pt.x, frame.wingSide)) continue
        const s = signedDist(pt.x, pt.y)
        if (s <= 1e-4) continue
        const hw = lateralWeight(projOf(pt.x, pt.y), frame.len, reach)
        if (hw <= 0) continue
        const r = clamp(s / span, 0, 1)
        const ramp = Math.sin(Math.PI * 0.5 * r) * hw
        pt.x = clampX(pt.x + op.shiftX * ramp)
        pt.y = clampY(pt.y + op.shiftY * ramp)
      }

      beam.chains[ci] = withCorners
    }
  }
}

function applySlice(beams: SculptBeam[], op: Extract<SculptOp, { kind: 'slice' }>): void {
  const frame = buildCutLineFrame(op.x1, op.y1, op.x2, op.y2)
  if (!frame) return
  const reach = clamp(op.reach, 40, 460)
  const gap = clamp(op.gap, 0, 48)
  const offX = op.shiftX + frame.nx * gap
  const offY = op.shiftY + frame.ny * gap
  const signedDist = (x: number, y: number) => (x - frame.x1) * frame.nx + (y - frame.y1) * frame.ny
  const projOf = (x: number, y: number) => (x - frame.x1) * frame.ux + (y - frame.y1) * frame.uy
  const inSliceSpan = (x: number, y: number) => {
    if (!wingAllowed(x, frame.wingSide)) return false
    const p = projOf(x, y)
    return p >= -reach * 0.55 && p <= frame.len + reach * 0.55
  }

  for (const beam of beams) {
    const nextChains: SculptVertex[][] = []
    for (const chain of beam.chains) {
      if (chain.length < 2) continue
      let current: SculptVertex[] = []
      const pushPt = (v: SculptVertex, shifted: boolean) => {
        if (shifted) {
          current.push({ x: clampX(v.x + offX), y: clampY(v.y + offY), ...(v.corner ? { corner: true } : {}) })
        } else {
          current.push({ x: v.x, y: v.y, ...(v.corner ? { corner: true } : {}) })
        }
      }
      const flush = () => {
        if (current.length >= 2) nextChains.push(current)
        current = []
      }

      const first = chain[0]
      const firstActive = inSliceSpan(first.x, first.y)
      pushPt(first, firstActive && signedDist(first.x, first.y) > 0)

      for (let i = 0; i < chain.length - 1; i++) {
        const a = chain[i]
        const b = chain[i + 1]
        const sa = signedDist(a.x, a.y)
        const sb = signedDist(b.x, b.y)
        const crosses = (sa <= 0 && sb > 0) || (sa > 0 && sb <= 0)
        if (crosses && Math.abs(sb - sa) > 1e-6) {
          const frac = clamp(-sa / (sb - sa), 0, 1)
          const ix = a.x + (b.x - a.x) * frac
          const iy = a.y + (b.y - a.y) * frac
          if (inSliceSpan(ix, iy)) {
            const goingLower = sa <= 0
            // Close upper/lower piece cleanly at the cut plane, then start a brand new disjoint subpath
            pushPt({ x: ix, y: iy }, !goingLower)
            flush()
            pushPt({ x: ix, y: iy }, goingLower)
            pushPt(b, goingLower)
            continue
          }
        }
        const bShifted = inSliceSpan(b.x, b.y) && sb > 0
        pushPt(b, bShifted)
      }
      flush()
    }
    beam.chains.length = 0
    for (const c of nextChains) beam.chains.push(c)
  }
}

function applyRipple(beams: SculptBeam[], op: Extract<SculptOp, { kind: 'ripple' }>): void {
  if (op.points.length === 0) return
  const r = clamp(op.radius, 35, 340)
  const amp = clamp(op.amplitude, 4, 80)
  const wavelength = clamp(op.wavelength, 36, 260)
  const kFreq = (Math.PI * 2) / wavelength
  const bounds = polylineBounds(op.points, r + 16)

  for (let bi = 0; bi < beams.length; bi++) {
    const phaseOffset = bi * 0.42
    for (const chain of beams[bi].chains) {
      for (let i = 0; i < chain.length; i++) {
        const pt = chain[i]
        if (pt.x < bounds.minX || pt.x > bounds.maxX || pt.y < bounds.minY || pt.y > bounds.maxY) continue
        const d = distToPolyline(pt.x, pt.y, op.points)
        const w = quinticFalloff(d, r)
        if (w <= 0) continue
        const phase = pt.y * kFreq + phaseOffset
        pt.x = clampX(pt.x + Math.sin(phase) * amp * w)
        pt.y = clampY(pt.y + Math.cos(phase) * amp * 0.14 * w)
      }
    }
  }
}

function chainLength(chain: readonly SculptVertex[]): number {
  let len = 0
  for (let i = 1; i < chain.length; i++) {
    len += Math.hypot(chain[i].x - chain[i - 1].x, chain[i].y - chain[i - 1].y)
  }
  return len
}

function findBoundaryCrossing(
  a: SculptVertex,
  b: SculptVertex,
  aInside: boolean,
  pts: readonly SculptPoint[],
  radius: number,
): SculptVertex {
  let lo = 0
  let hi = 1
  for (let iter = 0; iter < 6; iter++) {
    const mid = (lo + hi) * 0.5
    const mx = a.x + (b.x - a.x) * mid
    const my = a.y + (b.y - a.y) * mid
    const midInside = distToPolyline(mx, my, pts) <= radius
    if (midInside === aInside) lo = mid
    else hi = mid
  }
  const f = (lo + hi) * 0.5
  return { x: a.x + (b.x - a.x) * f, y: a.y + (b.y - a.y) * f }
}

function applyVoid(beams: SculptBeam[], op: Extract<SculptOp, { kind: 'void' }>): void {
  if (op.points.length === 0) return
  const r = clamp(op.radius, 20, 240)
  const bounds = polylineBounds(op.points, r + 10)

  for (const beam of beams) {
    const nextChains: SculptVertex[][] = []
    for (const chain of beam.chains) {
      if (chain.length < 2) continue
      let current: SculptVertex[] = []
      const flush = () => {
        if (current.length >= 2 && chainLength(current) >= 6) {
          nextChains.push(current)
        }
        current = []
      }

      const isInside = (p: SculptVertex): boolean => {
        if (p.x < bounds.minX || p.x > bounds.maxX || p.y < bounds.minY || p.y > bounds.maxY) return false
        return distToPolyline(p.x, p.y, op.points) <= r
      }

      let prev = chain[0]
      let prevIn = isInside(prev)
      if (!prevIn) current.push({ ...prev })

      for (let i = 1; i < chain.length; i++) {
        const cur = chain[i]
        const curIn = isInside(cur)
        if (!prevIn && !curIn) {
          current.push({ ...cur })
        } else if (!prevIn && curIn) {
          // Entering erased zone: place clean exit vertex on boundary and finish subpath
          current.push(findBoundaryCrossing(prev, cur, false, op.points, r))
          flush()
        } else if (prevIn && !curIn) {
          // Leaving erased zone: begin a fresh disjoint subpath right on boundary
          current.push(findBoundaryCrossing(prev, cur, true, op.points, r))
          current.push({ ...cur })
        }
        prev = cur
        prevIn = curIn
      }
      flush()
    }
    beam.chains.length = 0
    for (const c of nextChains) beam.chains.push(c)
  }
}

function applySingleOp(beams: SculptBeam[], op: SculptOp): void {
  switch (op.kind) {
    case 'push':
      applyPush(beams, op)
      break
    case 'pinch':
      applyPinch(beams, op)
      break
    case 'fold':
      applyFold(beams, op)
      break
    case 'slice':
      applySlice(beams, op)
      break
    case 'ripple':
      applyRipple(beams, op)
      break
    case 'void':
      applyVoid(beams, op)
      break
  }
}

/**
 * Evaluates a non-destructive SculptConfig (plus optional active live drag operation)
 * into clean topological beams with exact C^-1 subpath splits and C^0 corner tags.
 */
export function evaluateSculptBeams(cfg: SculptConfig, draftOp?: SculptOp | null): SculptBeam[] {
  const beams = generateBaseBeams(cfg)
  const ops = draftOp ? [...cfg.ops, draftOp] : cfg.ops
  for (const op of ops) {
    applySingleOp(beams, op)
    if (op.mirror) {
      applySingleOp(beams, mirrorSculptOp(op))
    }
  }
  return beams.filter(b => b.chains.length > 0)
}

/** Lightweight SVG polyline path generator for 60fps real-time drag feedback. */
export function sculptBeamsToSvgPaths(beams: readonly SculptBeam[]): SculptPreviewPath[] {
  const out: SculptPreviewPath[] = []
  for (const beam of beams) {
    const segs: string[] = []
    for (const chain of beam.chains) {
      if (chain.length < 2) continue
      const parts: string[] = new Array(chain.length)
      for (let i = 0; i < chain.length; i++) {
        const p = chain[i]
        parts[i] = `${i === 0 ? 'M' : 'L'}${p.x.toFixed(1)} ${p.y.toFixed(1)}`
      }
      segs.push(parts.join(''))
    }
    if (segs.length > 0) {
      out.push({ d: segs.join(' '), strokeOpacity: Number(beam.opacityWeight.toFixed(3)) })
    }
  }
  return out
}

/** Downsample a raw pointer stroke to compact JSON-friendly control points. */
export function simplifyStrokePoints(
  raw: readonly SculptPoint[],
  minSpacing = 14,
  maxPoints = BACKDROP_MAX_SCULPT_STROKE_POINTS,
): SculptPoint[] {
  if (raw.length === 0) return []
  const filtered: SculptPoint[] = [{ x: Math.round(raw[0].x * 10) / 10, y: Math.round(raw[0].y * 10) / 10 }]
  for (let i = 1; i < raw.length; i++) {
    const last = filtered[filtered.length - 1]
    const p = raw[i]
    if (Math.hypot(p.x - last.x, p.y - last.y) >= minSpacing || i === raw.length - 1) {
      filtered.push({ x: Math.round(p.x * 10) / 10, y: Math.round(p.y * 10) / 10 })
    }
  }
  if (filtered.length <= maxPoints) return filtered
  const resampled: SculptPoint[] = []
  for (let k = 0; k < maxPoints; k++) {
    const idx = Math.round((k / (maxPoints - 1)) * (filtered.length - 1))
    resampled.push(filtered[idx])
  }
  return resampled
}

/** Build a C^0 Fold crease operation from a single intuitive canvas drag gesture. */
export function buildFoldOpFromDrag(
  start: SculptPoint,
  end: SculptPoint,
  strength: number,
  radius: number,
  mirror: boolean,
): Extract<SculptOp, { kind: 'fold' }> | null {
  const dx = end.x - start.x
  const dy = end.y - start.y
  const len = Math.hypot(dx, dy)
  if (len < 12) return null
  const s = clamp(strength, 0.2, 1.5)
  const shiftX = Math.round(clamp(dx * 0.45 * s, -190, 190) * 10) / 10
  const shiftY = Math.round(clamp(dy * 0.14 * s, -70, 70) * 10) / 10
  return {
    kind: 'fold',
    x1: Math.round(start.x * 10) / 10,
    y1: Math.round(start.y * 10) / 10,
    x2: Math.round(end.x * 10) / 10,
    y2: Math.round(end.y * 10) / 10,
    shiftX: Math.abs(shiftX) < 8 ? (dx >= 0 ? 36 * s : -36 * s) : shiftX,
    shiftY,
    span: Math.round(clamp(radius * 1.25, 85, 360)),
    reach: Math.round(clamp(radius * 1.2, 80, 360)),
    mirror,
  }
}

/** Build a C^-1 Slice fault operation from a single intuitive canvas drag gesture. */
export function buildSliceOpFromDrag(
  start: SculptPoint,
  end: SculptPoint,
  strength: number,
  radius: number,
  mirror: boolean,
): Extract<SculptOp, { kind: 'slice' }> | null {
  const dx = end.x - start.x
  const dy = end.y - start.y
  const len = Math.hypot(dx, dy)
  if (len < 12) return null
  const s = clamp(strength, 0.2, 1.5)
  const rawShift = clamp(dx * 0.48 * s, -190, 190)
  const shiftX = Math.round((Math.abs(rawShift) < 18 ? (dx >= 0 ? 44 * s : -44 * s) : rawShift) * 10) / 10
  const shiftY = Math.round(clamp(dy * 0.12 * s, -48, 48) * 10) / 10
  return {
    kind: 'slice',
    x1: Math.round(start.x * 10) / 10,
    y1: Math.round(start.y * 10) / 10,
    x2: Math.round(end.x * 10) / 10,
    y2: Math.round(end.y * 10) / 10,
    shiftX,
    shiftY,
    gap: Math.round(clamp(12 + 10 * s, 8, 36)),
    reach: Math.round(clamp(radius * 1.15, 70, 360)),
    mirror,
  }
}
