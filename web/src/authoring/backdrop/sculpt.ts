import {
  BACKDROP_DEFAULT_MOBILE_VIEWBOX,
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

interface PolySegment {
  readonly ax: number
  readonly ay: number
  readonly abx: number
  readonly aby: number
  readonly invLenSq: number
}

interface Aabb {
  readonly minX: number
  readonly maxX: number
  readonly minY: number
  readonly maxY: number
}

const SAFE_X_MIN = -152
const SAFE_X_MAX = BACKDROP_LOGICAL_WIDTH + 152
const SAFE_Y_MIN = -92
const SAFE_Y_MAX = BACKDROP_LOGICAL_HEIGHT + 92
const BASE_SAMPLES = 88
const MAX_CHAIN_VERTICES = 192
const SUBDIVIDE_THRESHOLD_SQ = 18 * 18

function clamp(v: number, lo: number, hi: number): number {
  return v < lo ? lo : v > hi ? hi : v
}

function clampX(x: number): number {
  return x < SAFE_X_MIN ? SAFE_X_MIN : x > SAFE_X_MAX ? SAFE_X_MAX : x
}

function clampY(y: number): number {
  return y < SAFE_Y_MIN ? SAFE_Y_MIN : y > SAFE_Y_MAX ? SAFE_Y_MAX : y
}

/** C^2 quintic smoothstep falloff using precomputed inverse radius (zero divisions in hot loop). */
function quinticFalloffInv(dist: number, invR: number): number {
  const q = 1 - dist * invR
  if (q <= 0) return 0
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

function precomputePolySegments(pts: readonly SculptPoint[]): PolySegment[] {
  const n = pts.length - 1
  if (n <= 0) return []
  const out = new Array<PolySegment>(n)
  for (let i = 0; i < n; i++) {
    const ax = pts[i].x
    const ay = pts[i].y
    const abx = pts[i + 1].x - ax
    const aby = pts[i + 1].y - ay
    const lenSq = abx * abx + aby * aby
    out[i] = { ax, ay, abx, aby, invLenSq: lenSq > 1e-9 ? 1 / lenSq : 0 }
  }
  return out
}

function distSqToPrecomputedPolyline(
  px: number,
  py: number,
  pts: readonly SculptPoint[],
  segs: readonly PolySegment[],
): number {
  const segLen = segs.length
  if (segLen === 0) {
    if (pts.length === 0) return Infinity
    const dx = px - pts[0].x
    const dy = py - pts[0].y
    return dx * dx + dy * dy
  }
  let bestSq = Infinity
  for (let i = 0; i < segLen; i++) {
    const s = segs[i]
    const pax = px - s.ax
    const pay = py - s.ay
    let dx: number
    let dy: number
    if (s.invLenSq === 0) {
      dx = pax
      dy = pay
    } else {
      let t = (pax * s.abx + pay * s.aby) * s.invLenSq
      if (t < 0) t = 0
      else if (t > 1) t = 1
      dx = pax - s.abx * t
      dy = pay - s.aby * t
    }
    const dSq = dx * dx + dy * dy
    if (dSq < bestSq) bestSq = dSq
  }
  return bestSq
}

function polylineBounds(pts: readonly SculptPoint[], pad: number): Aabb {
  let minX = Infinity
  let maxX = -Infinity
  let minY = Infinity
  let maxY = -Infinity
  for (let i = 0; i < pts.length; i++) {
    const p = pts[i]
    if (p.x < minX) minX = p.x
    if (p.x > maxX) maxX = p.x
    if (p.y < minY) minY = p.y
    if (p.y > maxY) maxY = p.y
  }
  return { minX: minX - pad, maxX: maxX + pad, minY: minY - pad, maxY: maxY + pad }
}

function chainIntersectsAabb(chain: readonly SculptVertex[], box: Aabb): boolean {
  let minX = Infinity
  let maxX = -Infinity
  let minY = Infinity
  let maxY = -Infinity
  for (let i = 0; i < chain.length; i++) {
    const p = chain[i]
    if (p.x < minX) minX = p.x
    if (p.x > maxX) maxX = p.x
    if (p.y < minY) minY = p.y
    if (p.y > maxY) maxY = p.y
  }
  return maxX >= box.minX && minX <= box.maxX && maxY >= box.minY && minY <= box.maxY
}

/** Fast flat clone of evaluated beams for O(1-op) incremental 120fps drag previews. */
export function cloneSculptBeams(beams: readonly SculptBeam[]): SculptBeam[] {
  const out = new Array<SculptBeam>(beams.length)
  for (let i = 0; i < beams.length; i++) {
    const b = beams[i]
    const chains = new Array<SculptVertex[]>(b.chains.length)
    for (let ci = 0; ci < b.chains.length; ci++) {
      const src = b.chains[ci]
      const dst = new Array<SculptVertex>(src.length)
      for (let k = 0; k < src.length; k++) {
        const v = src[k]
        dst[k] = v.corner ? { x: v.x, y: v.y, corner: true } : { x: v.x, y: v.y }
      }
      chains[ci] = dst
    }
    out[i] = { opacityWeight: b.opacityWeight, chains }
  }
  return out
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

      const pts = new Array<SculptVertex>(BASE_SAMPLES + 1)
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
  const nPts = op.points.length
  if (nPts < 2) return
  const r = clamp(op.radius, 30, 360)
  const rSq = r * r
  const invR = 1 / r
  const strength = clamp(op.strength, 0.1, 1.5)
  const bounds = polylineBounds(op.points, r + 48)

  // Flat typed step arrays eliminate per-step object allocations in hot drag frames
  const maxStep = Math.max(10, r * 0.24)
  const stepCx: number[] = []
  const stepCy: number[] = []
  const stepDx: number[] = []
  const stepDy: number[] = []
  for (let i = 0; i < nPts - 1; i++) {
    const a = op.points[i]
    const b = op.points[i + 1]
    const dx = b.x - a.x
    const dy = b.y - a.y
    const dist = Math.sqrt(dx * dx + dy * dy)
    if (dist < 0.5) continue
    const nSub = Math.max(1, Math.min(10, Math.ceil(dist / maxStep)))
    const scale = (strength * 0.72) / nSub
    const sdx = dx * scale
    const sdy = dy * scale
    for (let s = 0; s < nSub; s++) {
      const f = (s + 0.5) / nSub
      stepCx.push(a.x + dx * f)
      stepCy.push(a.y + dy * f)
      stepDx.push(sdx)
      stepDy.push(sdy)
    }
  }
  const nSteps = stepCx.length
  if (nSteps === 0) return

  for (let bi = 0; bi < beams.length; bi++) {
    const chains = beams[bi].chains
    for (let ci = 0; ci < chains.length; ci++) {
      const chain = chains[ci]
      if (!chainIntersectsAabb(chain, bounds)) continue
      for (let i = 0; i < chain.length; i++) {
        const pt = chain[i]
        let x = pt.x
        let y = pt.y
        if (x < bounds.minX || x > bounds.maxX || y < bounds.minY || y > bounds.maxY) continue
        for (let s = 0; s < nSteps; s++) {
          const rx = x - stepCx[s]
          if (rx > r || rx < -r) continue
          const ry = y - stepCy[s]
          if (ry > r || ry < -r) continue
          const dSq = rx * rx + ry * ry
          if (dSq >= rSq) continue
          const w = quinticFalloffInv(Math.sqrt(dSq), invR)
          if (w > 0) {
            x += stepDx[s] * w
            y += stepDy[s] * w
          }
        }
        pt.x = clampX(x)
        pt.y = clampY(y)
      }
    }
  }
}

function applyPinch(beams: SculptBeam[], op: Extract<SculptOp, { kind: 'pinch' }>): void {
  const nPts = op.points.length
  if (nPts === 0) return
  const r = clamp(op.radius, 30, 360)
  const rSq = r * r
  const invR = 1 / r
  const strength = clamp(op.strength, -1.2, 1.2)
  if (Math.abs(strength) < 1e-4) return
  const bounds = polylineBounds(op.points, r + 24)

  const perSampleScale = nPts === 1 ? 1 : clamp(2.4 / Math.sqrt(nPts), 0.22, 0.85)
  const factor = strength * 0.42 * perSampleScale

  for (let bi = 0; bi < beams.length; bi++) {
    const chains = beams[bi].chains
    for (let ci = 0; ci < chains.length; ci++) {
      const chain = chains[ci]
      if (!chainIntersectsAabb(chain, bounds)) continue
      for (let i = 0; i < chain.length; i++) {
        const pt = chain[i]
        let x = pt.x
        let y = pt.y
        if (x < bounds.minX || x > bounds.maxX || y < bounds.minY || y > bounds.maxY) continue
        for (let k = 0; k < nPts; k++) {
          const c = op.points[k]
          const dx = c.x - x
          if (dx > r || dx < -r) continue
          const dy = c.y - y
          if (dy > r || dy < -r) continue
          const dSq = dx * dx + dy * dy
          if (dSq >= rSq || dSq < 1e-8) continue
          const dist = Math.sqrt(dSq)
          const w = quinticFalloffInv(dist, invR)
          if (factor > 0) {
            const pull = clamp(factor * w, 0, 0.52)
            x += dx * pull
            y += dy * pull * 0.45
          } else {
            const pushDist = (-factor) * w * (r - dist) * 0.62
            const invDist = 1 / dist
            x -= dx * invDist * pushDist
            y -= dy * invDist * pushDist * 0.45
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
  const len = Math.sqrt(dx * dx + dy * dy)
  if (len < 6) return null
  const invLen = 1 / len
  const ux = dx * invLen
  const uy = dy * invLen
  let nx = -uy
  let ny = ux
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

function lateralWeight(proj: number, len: number, invReach: number): number {
  if (proj >= 0 && proj <= len) return 1
  const beyond = proj < 0 ? -proj : proj - len
  return quinticFalloffInv(beyond, invReach)
}

function applyFold(beams: SculptBeam[], op: Extract<SculptOp, { kind: 'fold' }>): void {
  const frame = buildCutLineFrame(op.x1, op.y1, op.x2, op.y2)
  if (!frame) return
  const span = clamp(op.span, 50, 420)
  const invSpan = 1 / span
  const reach = clamp(op.reach, 40, 460)
  const invReach = 1 / reach
  const { x1, y1, ux, uy, nx, ny, len, wingSide } = frame
  const halfPi = Math.PI * 0.5

  for (let bi = 0; bi < beams.length; bi++) {
    const chains = beams[bi].chains
    for (let ci = 0; ci < chains.length; ci++) {
      const chain = chains[ci]
      if (chain.length < 2) continue

      const withCorners: SculptVertex[] = [chain[0]]
      for (let i = 0; i < chain.length - 1; i++) {
        const a = chain[i]
        const b = chain[i + 1]
        const sa = (a.x - x1) * nx + (a.y - y1) * ny
        const sb = (b.x - x1) * nx + (b.y - y1) * ny
        if ((sa < -1e-4 && sb > 1e-4) || (sa > 1e-4 && sb < -1e-4)) {
          const frac = -sa / (sb - sa)
          const ix = a.x + (b.x - a.x) * frac
          const iy = a.y + (b.y - a.y) * frac
          const proj = (ix - x1) * ux + (iy - y1) * uy
          if (wingAllowed(ix, wingSide) && lateralWeight(proj, len, invReach) > 0.05) {
            withCorners.push({ x: ix, y: iy, corner: true })
          }
        }
        withCorners.push(b)
      }

      for (let i = 0; i < withCorners.length; i++) {
        const pt = withCorners[i]
        if (!wingAllowed(pt.x, wingSide)) continue
        const s = (pt.x - x1) * nx + (pt.y - y1) * ny
        if (s <= 1e-4) continue
        const proj = (pt.x - x1) * ux + (pt.y - y1) * uy
        const hw = lateralWeight(proj, len, invReach)
        if (hw <= 0) continue
        const r = s * invSpan
        const ramp = (r >= 1 ? 1 : Math.sin(halfPi * r)) * hw
        pt.x = clampX(pt.x + op.shiftX * ramp)
        pt.y = clampY(pt.y + op.shiftY * ramp)
      }

      chains[ci] = withCorners
    }
  }
}

function applySlice(beams: SculptBeam[], op: Extract<SculptOp, { kind: 'slice' }>): void {
  const frame = buildCutLineFrame(op.x1, op.y1, op.x2, op.y2)
  if (!frame) return
  const reach = clamp(op.reach, 40, 460)
  const gap = clamp(op.gap, 0, 48)
  const { x1, y1, ux, uy, nx, ny, len, wingSide } = frame
  const offX = op.shiftX + nx * gap
  const offY = op.shiftY + ny * gap
  const minProj = -reach * 0.55
  const maxProj = len + reach * 0.55

  const inSliceSpan = (x: number, y: number) => {
    if (!wingAllowed(x, wingSide)) return false
    const p = (x - x1) * ux + (y - y1) * uy
    return p >= minProj && p <= maxProj
  }

  for (let bi = 0; bi < beams.length; bi++) {
    const beam = beams[bi]
    const nextChains: SculptVertex[][] = []
    for (let ci = 0; ci < beam.chains.length; ci++) {
      const chain = beam.chains[ci]
      if (chain.length < 2) continue
      let current: SculptVertex[] = []
      const pushPt = (v: SculptVertex, shifted: boolean) => {
        if (shifted) {
          current.push(v.corner
            ? { x: clampX(v.x + offX), y: clampY(v.y + offY), corner: true }
            : { x: clampX(v.x + offX), y: clampY(v.y + offY) })
        } else {
          current.push(v.corner ? { x: v.x, y: v.y, corner: true } : { x: v.x, y: v.y })
        }
      }
      const flush = () => {
        if (current.length >= 2) nextChains.push(current)
        current = []
      }

      const first = chain[0]
      const s0 = (first.x - x1) * nx + (first.y - y1) * ny
      pushPt(first, inSliceSpan(first.x, first.y) && s0 > 0)

      for (let i = 0; i < chain.length - 1; i++) {
        const a = chain[i]
        const b = chain[i + 1]
        const sa = (a.x - x1) * nx + (a.y - y1) * ny
        const sb = (b.x - x1) * nx + (b.y - y1) * ny
        const crosses = (sa <= 0 && sb > 0) || (sa > 0 && sb <= 0)
        if (crosses && Math.abs(sb - sa) > 1e-6) {
          const frac = clamp(-sa / (sb - sa), 0, 1)
          const ix = a.x + (b.x - a.x) * frac
          const iy = a.y + (b.y - a.y) * frac
          if (inSliceSpan(ix, iy)) {
            const goingLower = sa <= 0
            pushPt({ x: ix, y: iy }, !goingLower)
            flush()
            pushPt({ x: ix, y: iy }, goingLower)
            pushPt(b, goingLower)
            continue
          }
        }
        pushPt(b, inSliceSpan(b.x, b.y) && sb > 0)
      }
      flush()
    }
    beam.chains.length = 0
    for (let i = 0; i < nextChains.length; i++) beam.chains.push(nextChains[i])
  }
}

function applyRipple(beams: SculptBeam[], op: Extract<SculptOp, { kind: 'ripple' }>): void {
  if (op.points.length === 0) return
  const r = clamp(op.radius, 35, 340)
  const rSq = r * r
  const invR = 1 / r
  const amp = clamp(op.amplitude, 4, 80)
  const wavelength = clamp(op.wavelength, 36, 260)
  const kFreq = (Math.PI * 2) / wavelength
  const bounds = polylineBounds(op.points, r + 16)
  const segs = precomputePolySegments(op.points)

  for (let bi = 0; bi < beams.length; bi++) {
    const phaseOffset = bi * 0.42
    const chains = beams[bi].chains
    for (let ci = 0; ci < chains.length; ci++) {
      const chain = chains[ci]
      if (!chainIntersectsAabb(chain, bounds)) continue
      for (let i = 0; i < chain.length; i++) {
        const pt = chain[i]
        if (pt.x < bounds.minX || pt.x > bounds.maxX || pt.y < bounds.minY || pt.y > bounds.maxY) continue
        const dSq = distSqToPrecomputedPolyline(pt.x, pt.y, op.points, segs)
        if (dSq >= rSq) continue
        const w = quinticFalloffInv(Math.sqrt(dSq), invR)
        if (w <= 0) continue
        const phase = pt.y * kFreq + phaseOffset
        // Primary harmonic + delicate 2nd-harmonic overtone for organic silk flow
        const wave = Math.sin(phase) + 0.16 * Math.sin(phase * 2 + 0.7)
        pt.x = clampX(pt.x + wave * amp * 0.9 * w)
        pt.y = clampY(pt.y + Math.cos(phase) * amp * 0.12 * w)
      }
    }
  }
}

function chainLength(chain: readonly SculptVertex[]): number {
  let len = 0
  for (let i = 1; i < chain.length; i++) {
    const dx = chain[i].x - chain[i - 1].x
    const dy = chain[i].y - chain[i - 1].y
    len += Math.sqrt(dx * dx + dy * dy)
  }
  return len
}

function findBoundaryCrossing(
  a: SculptVertex,
  b: SculptVertex,
  aInside: boolean,
  pts: readonly SculptPoint[],
  segs: readonly PolySegment[],
  rSq: number,
): SculptVertex {
  let lo = 0
  let hi = 1
  for (let iter = 0; iter < 6; iter++) {
    const mid = (lo + hi) * 0.5
    const mx = a.x + (b.x - a.x) * mid
    const my = a.y + (b.y - a.y) * mid
    const midInside = distSqToPrecomputedPolyline(mx, my, pts, segs) <= rSq
    if (midInside === aInside) lo = mid
    else hi = mid
  }
  const f = (lo + hi) * 0.5
  return { x: a.x + (b.x - a.x) * f, y: a.y + (b.y - a.y) * f }
}

function applyVoid(beams: SculptBeam[], op: Extract<SculptOp, { kind: 'void' }>): void {
  if (op.points.length === 0) return
  const r = clamp(op.radius, 20, 240)
  const rSq = r * r
  const bounds = polylineBounds(op.points, r + 10)
  const segs = precomputePolySegments(op.points)

  for (let bi = 0; bi < beams.length; bi++) {
    const beam = beams[bi]
    const nextChains: SculptVertex[][] = []
    for (let ci = 0; ci < beam.chains.length; ci++) {
      const chain = beam.chains[ci]
      if (chain.length < 2) continue
      if (!chainIntersectsAabb(chain, bounds)) {
        nextChains.push(chain)
        continue
      }
      let current: SculptVertex[] = []
      const flush = () => {
        if (current.length >= 2 && chainLength(current) >= 6) {
          nextChains.push(current)
        }
        current = []
      }

      const isInside = (p: SculptVertex): boolean => {
        if (p.x < bounds.minX || p.x > bounds.maxX || p.y < bounds.minY || p.y > bounds.maxY) return false
        return distSqToPrecomputedPolyline(p.x, p.y, op.points, segs) <= rSq
      }

      let prev = chain[0]
      let prevIn = isInside(prev)
      if (!prevIn) current.push(prev.corner ? { x: prev.x, y: prev.y, corner: true } : { x: prev.x, y: prev.y })

      for (let i = 1; i < chain.length; i++) {
        const cur = chain[i]
        const curIn = isInside(cur)
        if (!prevIn && !curIn) {
          current.push(cur.corner ? { x: cur.x, y: cur.y, corner: true } : { x: cur.x, y: cur.y })
        } else if (!prevIn && curIn) {
          current.push(findBoundaryCrossing(prev, cur, false, op.points, segs, rSq))
          flush()
        } else if (prevIn && !curIn) {
          current.push(findBoundaryCrossing(prev, cur, true, op.points, segs, rSq))
          current.push(cur.corner ? { x: cur.x, y: cur.y, corner: true } : { x: cur.x, y: cur.y })
        }
        prev = cur
        prevIn = curIn
      }
      flush()
    }
    beam.chains.length = 0
    for (let i = 0; i < nextChains.length; i++) beam.chains.push(nextChains[i])
  }
}

/**
 * Adaptive subdivision of stretched smooth edges (keeps strong Push/Pinch warps silky
 * without polygon faceting) + delicate corner-preserving micro-smoothing.
 */
function refineChain(chain: SculptVertex[]): SculptVertex[] {
  const n = chain.length
  if (n < 3) return chain

  // 1. Subdivide stretched spans with Catmull-Rom midpoints while honoring C^0 corner breaks
  let needsSubdiv = false
  for (let i = 0; i < n - 1; i++) {
    const dx = chain[i + 1].x - chain[i].x
    const dy = chain[i + 1].y - chain[i].y
    if (dx * dx + dy * dy > SUBDIVIDE_THRESHOLD_SQ) {
      needsSubdiv = true
      break
    }
  }

  let pts = chain
  if (needsSubdiv && n < MAX_CHAIN_VERTICES) {
    const out: SculptVertex[] = [chain[0]]
    for (let i = 0; i < n - 1; i++) {
      const p1 = chain[i]
      const p2 = chain[i + 1]
      const dx = p2.x - p1.x
      const dy = p2.y - p1.y
      const dSq = dx * dx + dy * dy
      if (dSq > SUBDIVIDE_THRESHOLD_SQ && out.length < MAX_CHAIN_VERTICES - 1) {
        const p0 = i > 0 && !p1.corner ? chain[i - 1] : p1
        const p3 = i + 2 < n && !p2.corner ? chain[i + 2] : p2
        // Catmull-Rom evaluation at u = 0.5
        const mx = 0.5 * (p1.x + p2.x) + 0.0625 * (p1.x - p0.x + p2.x - p3.x)
        const my = 0.5 * (p1.y + p2.y) + 0.0625 * (p1.y - p0.y + p2.y - p3.y)
        out.push({ x: clampX(mx), y: clampY(my) })
      }
      out.push(p2)
    }
    pts = out
  }

  // 2. Gentle 1-pass Laplacian relaxation (alpha=0.16) strictly preserving endpoints & C^0 corners
  const m = pts.length
  if (m < 4) return pts
  const xs = new Float64Array(m)
  const ys = new Float64Array(m)
  xs[0] = pts[0].x
  ys[0] = pts[0].y
  xs[m - 1] = pts[m - 1].x
  ys[m - 1] = pts[m - 1].y
  for (let i = 1; i < m - 1; i++) {
    const p = pts[i]
    if (p.corner) {
      xs[i] = p.x
      ys[i] = p.y
    } else {
      xs[i] = p.x * 0.84 + (pts[i - 1].x + pts[i + 1].x) * 0.08
      ys[i] = p.y * 0.84 + (pts[i - 1].y + pts[i + 1].y) * 0.08
    }
  }
  for (let i = 1; i < m - 1; i++) {
    pts[i].x = clampX(xs[i])
    pts[i].y = clampY(ys[i])
  }
  return pts
}

function refineSculptBeams(beams: SculptBeam[]): void {
  for (let bi = 0; bi < beams.length; bi++) {
    const chains = beams[bi].chains
    for (let ci = 0; ci < chains.length; ci++) {
      chains[ci] = refineChain(chains[ci])
    }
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

/** Apply a single sculpt operation (plus horizontal mirror if enabled) directly to a beam snapshot. */
export function applySculptOpToBeams(beams: SculptBeam[], op: SculptOp): SculptBeam[] {
  applySingleOp(beams, op)
  if (op.mirror) {
    applySingleOp(beams, mirrorSculptOp(op))
  }
  if (op.kind === 'push' || op.kind === 'pinch' || op.kind === 'ripple') {
    refineSculptBeams(beams)
  }
  return beams.filter(b => b.chains.length > 0)
}

/**
 * Evaluates a non-destructive SculptConfig (plus optional active live drag operation)
 * into clean topological beams with exact C^-1 subpath splits and C^0 corner tags.
 */
export function evaluateSculptBeams(cfg: SculptConfig, draftOp?: SculptOp | null): SculptBeam[] {
  const beams = generateBaseBeams(cfg)
  let needsRefine = false
  const ops = cfg.ops
  for (let i = 0; i < ops.length; i++) {
    const op = ops[i]
    applySingleOp(beams, op)
    if (op.mirror) applySingleOp(beams, mirrorSculptOp(op))
    if (op.kind === 'push' || op.kind === 'pinch' || op.kind === 'ripple') needsRefine = true
  }
  if (draftOp) {
    applySingleOp(beams, draftOp)
    if (draftOp.mirror) applySingleOp(beams, mirrorSculptOp(draftOp))
    if (draftOp.kind === 'push' || draftOp.kind === 'pinch' || draftOp.kind === 'ripple') needsRefine = true
  }
  if (needsRefine) {
    refineSculptBeams(beams)
  }
  return beams.filter(b => b.chains.length > 0)
}

/**
 * Smooth quadratic-midpoint SVG path generator for 60/120fps drag previews.
 * Uses Q spline curves across smooth interior vertices and exact L snaps at C^0 corners,
 * matching the final baked cubic Bezier silhouette with zero visual pop on pointer release.
 */
export function sculptBeamsToSvgPaths(beams: readonly SculptBeam[]): SculptPreviewPath[] {
  const out: SculptPreviewPath[] = []
  for (let bi = 0; bi < beams.length; bi++) {
    const beam = beams[bi]
    const segs: string[] = []
    for (let ci = 0; ci < beam.chains.length; ci++) {
      const chain = beam.chains[ci]
      const n = chain.length
      if (n < 2) continue
      const parts: string[] = [`M${chain[0].x.toFixed(1)} ${chain[0].y.toFixed(1)}`]
      if (n === 2) {
        parts.push(`L${chain[1].x.toFixed(1)} ${chain[1].y.toFixed(1)}`)
      } else {
        for (let i = 1; i < n - 1; i++) {
          const cur = chain[i]
          const next = chain[i + 1]
          if (cur.corner) {
            parts.push(`L${cur.x.toFixed(1)} ${cur.y.toFixed(1)}`)
          } else if (next.corner) {
            parts.push(`Q${cur.x.toFixed(1)} ${cur.y.toFixed(1)} ${next.x.toFixed(1)} ${next.y.toFixed(1)}`)
          } else {
            const mx = (cur.x + next.x) * 0.5
            const my = (cur.y + next.y) * 0.5
            parts.push(`Q${cur.x.toFixed(1)} ${cur.y.toFixed(1)} ${mx.toFixed(1)} ${my.toFixed(1)}`)
          }
        }
        const last = chain[n - 1]
        parts.push(`L${last.x.toFixed(1)} ${last.y.toFixed(1)}`)
      }
      segs.push(parts.join(''))
    }
    if (segs.length > 0) {
      out.push({ d: segs.join(' '), strokeOpacity: Number(beam.opacityWeight.toFixed(3)) })
    }
  }
  return out
}

/** Suggest a balanced mobileViewBox framing the highest-activity focal zone on the right wing. */
export function suggestSculptMobileViewBox(cfg: SculptConfig): [number, number, number, number] {
  const vw = 520
  const vh = 420
  const vx = Math.round(clamp(BACKDROP_LOGICAL_WIDTH - cfg.wingMargin - cfg.wingWidth - 260, 960, BACKDROP_LOGICAL_WIDTH - vw))
  if (cfg.ops.length === 0) {
    return [vx, BACKDROP_DEFAULT_MOBILE_VIEWBOX[1], vw, vh]
  }
  let sumY = 0
  let weightSum = 0
  for (const op of cfg.ops) {
    // Prioritize Fold and Slice transitions for focal framing
    const weight = op.kind === 'fold' || op.kind === 'slice' ? 2.5 : 1
    if (op.kind === 'fold' || op.kind === 'slice') {
      sumY += ((op.y1 + op.y2) * 0.5) * weight
      weightSum += weight
    } else if (op.points.length > 0) {
      let localY = 0
      for (const p of op.points) localY += p.y
      sumY += (localY / op.points.length) * weight
      weightSum += weight
    }
  }
  const focusY = weightSum > 0 ? sumY / weightSum : 330
  const vy = Math.round(clamp(focusY - vh * 0.48, 24, BACKDROP_LOGICAL_HEIGHT - vh - 24))
  return [vx, vy, vw, vh]
}

/** Downsample a raw pointer stroke to compact JSON-friendly control points. */
export function simplifyStrokePoints(
  raw: readonly SculptPoint[],
  minSpacing = 14,
  maxPoints = BACKDROP_MAX_SCULPT_STROKE_POINTS,
): SculptPoint[] {
  if (raw.length === 0) return []
  const minSq = minSpacing * minSpacing
  const filtered: SculptPoint[] = [{ x: Math.round(raw[0].x * 10) / 10, y: Math.round(raw[0].y * 10) / 10 }]
  for (let i = 1; i < raw.length; i++) {
    const last = filtered[filtered.length - 1]
    const p = raw[i]
    const dx = p.x - last.x
    const dy = p.y - last.y
    if (dx * dx + dy * dy >= minSq || i === raw.length - 1) {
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
  const len = Math.sqrt(dx * dx + dy * dy)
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
  const len = Math.sqrt(dx * dx + dy * dy)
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
