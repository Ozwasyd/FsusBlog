import {
  encodeBackdropPack,
  type BackdropCubic,
  type BackdropPackPathInput,
  type BackdropSubpath,
} from '../../../contracts/article-backdrop.ts'
import { ProtocolError } from '../../../contracts/binary.ts'
import { WireLimits } from '../../../contracts/wire-constants.generated.ts'
import { CompiledExpr, compileExpression, ExprError, type EvalEnv } from './ast.ts'
import { evaluateSculptBeams, type SculptVertex } from './sculpt.ts'
import {
  BACKDROP_MAX_TOTAL_BEAMS,
  normalizeBackdropSource,
  type AnchorPoint,
  type BackdropCompileError,
  type BackdropCompileResult,
  type BackdropSource,
  type BeamGroup,
  type JoinMode,
} from './types.ts'

interface Vec2 {
  readonly x: number
  readonly y: number
}

interface SpineSample {
  readonly x: number
  readonly y: number
  readonly tx: number
  readonly ty: number
  readonly nx: number
  readonly ny: number
}

interface GuideSpine {
  readonly anchors: readonly AnchorPoint[]
  eval(t: number): SpineSample
}

const MAX_TOTAL_SAMPLES = 24_000
const MAX_TOTAL_CUBICS = 420
const MAX_TOTAL_SUBPATHS = 256
const MAX_CUBICS_PER_SUBPATH = 256
const DEFAULT_DEADLINE_MS = 38

function clamp(v: number, lo: number, hi: number): number {
  return v < lo ? lo : v > hi ? hi : v
}

function hypot2(dx: number, dy: number): number {
  return Math.sqrt(dx * dx + dy * dy)
}

function normalizeVec(dx: number, dy: number, fallbackX = 0, fallbackY = 1): Vec2 {
  const len = hypot2(dx, dy)
  if (len <= 1e-9) return { x: fallbackX, y: fallbackY }
  return { x: dx / len, y: dy / len }
}

/**
 * Builds an arc-length-parameterized Hermite guide spine with monotone tangent clamping
 * and strict one-sided endpoint derivatives (zero overshoot).
 */
export function buildGuideSpine(anchors: readonly AnchorPoint[]): GuideSpine {
  const pts = anchors.length >= 2 ? anchors : [{ x: 220, y: 40 }, { x: 220, y: 960 }]
  const m = pts.length
  const segLen: number[] = new Array(m - 1)
  const cumT: number[] = new Array(m)
  cumT[0] = 0
  let totalLen = 0
  for (let i = 0; i < m - 1; i++) {
    const d = Math.max(1e-4, hypot2(pts[i + 1].x - pts[i].x, pts[i + 1].y - pts[i].y))
    segLen[i] = d
    totalLen += d
    cumT[i + 1] = totalLen
  }
  for (let i = 0; i < m; i++) cumT[i] /= totalLen

  // Compute Hermite tangents in parameter space with one-sided endpoints
  const tangents: Vec2[] = new Array(m)
  for (let i = 0; i < m; i++) {
    if (i === 0) {
      const dt = Math.max(1e-6, cumT[1] - cumT[0])
      tangents[0] = { x: (pts[1].x - pts[0].x) / dt, y: (pts[1].y - pts[0].y) / dt }
    } else if (i === m - 1) {
      const dt = Math.max(1e-6, cumT[m - 1] - cumT[m - 2])
      tangents[i] = { x: (pts[m - 1].x - pts[m - 2].x) / dt, y: (pts[m - 1].y - pts[m - 2].y) / dt }
    } else {
      const dtPrev = Math.max(1e-6, cumT[i] - cumT[i - 1])
      const dtNext = Math.max(1e-6, cumT[i + 1] - cumT[i])
      const sx1 = (pts[i].x - pts[i - 1].x) / dtPrev
      const sy1 = (pts[i].y - pts[i - 1].y) / dtPrev
      const sx2 = (pts[i + 1].x - pts[i].x) / dtNext
      const sy2 = (pts[i + 1].y - pts[i].y) / dtNext
      // Weighted harmonic/average tangent to prevent loops on sharp turns
      const w1 = dtNext / (dtPrev + dtNext)
      const w2 = dtPrev / (dtPrev + dtNext)
      tangents[i] = { x: sx1 * w1 + sx2 * w2, y: sy1 * w1 + sy2 * w2 }
    }
  }

  return {
    anchors: pts,
    eval(rawT: number): SpineSample {
      const t = clamp(rawT, 0, 1)
      let idx = 0
      while (idx < m - 2 && t > cumT[idx + 1]) idx++
      const t0 = cumT[idx]
      const t1 = cumT[idx + 1]
      const h = Math.max(1e-6, t1 - t0)
      const u = clamp((t - t0) / h, 0, 1)
      const u2 = u * u
      const u3 = u2 * u

      const h00 = 2 * u3 - 3 * u2 + 1
      const h10 = u3 - 2 * u2 + u
      const h01 = -2 * u3 + 3 * u2
      const h11 = u3 - u2

      const p0 = pts[idx]
      const p1 = pts[idx + 1]
      const m0 = tangents[idx]
      const m1 = tangents[idx + 1]

      const x = h00 * p0.x + h10 * h * m0.x + h01 * p1.x + h11 * h * m1.x
      const y = h00 * p0.y + h10 * h * m0.y + h01 * p1.y + h11 * h * m1.y

      const dh00 = 6 * u2 - 6 * u
      const dh10 = 3 * u2 - 4 * u + 1
      const dh01 = -6 * u2 + 6 * u
      const dh11 = 3 * u2 - 2 * u

      const dx = (dh00 * p0.x + dh01 * p1.x) / h + dh10 * m0.x + dh11 * m1.x
      const dy = (dh00 * p0.y + dh01 * p1.y) / h + dh10 * m0.y + dh11 * m1.y
      const tan = normalizeVec(dx, dy, 0, 1)
      // Right-hand normal for downward spine (tx=0, ty=1 -> nx=1, ny=0)
      return { x, y, tx: tan.x, ty: tan.y, nx: tan.y, ny: -tan.x }
    },
  }
}

// ============================================================================
// Adaptive Cubic Bezier Curve Fitter (Philip J. Schneider, Graphics Gems)
// ============================================================================

function evalCubic(p0: Vec2, p1: Vec2, p2: Vec2, p3: Vec2, u: number): Vec2 {
  const m = 1 - u
  const m2 = m * m
  const u2 = u * u
  return {
    x: m2 * m * p0.x + 3 * m2 * u * p1.x + 3 * m * u2 * p2.x + u2 * u * p3.x,
    y: m2 * m * p0.y + 3 * m2 * u * p1.y + 3 * m * u2 * p2.y + u2 * u * p3.y,
  }
}

function evalCubicD1(p0: Vec2, p1: Vec2, p2: Vec2, p3: Vec2, u: number): Vec2 {
  const m = 1 - u
  return {
    x: 3 * m * m * (p1.x - p0.x) + 6 * m * u * (p2.x - p1.x) + 3 * u * u * (p3.x - p2.x),
    y: 3 * m * m * (p1.y - p0.y) + 6 * m * u * (p2.y - p1.y) + 3 * u * u * (p3.y - p2.y),
  }
}

function evalCubicD2(p0: Vec2, p1: Vec2, p2: Vec2, p3: Vec2, u: number): Vec2 {
  const m = 1 - u
  return {
    x: 6 * m * (p2.x - 2 * p1.x + p0.x) + 6 * u * (p3.x - 2 * p2.x + p1.x),
    y: 6 * m * (p2.y - 2 * p1.y + p0.y) + 6 * u * (p3.y - 2 * p2.y + p1.y),
  }
}

function chordLengthParameterize(pts: readonly Vec2[], first: number, last: number): number[] {
  const u: number[] = new Array(last - first + 1)
  u[0] = 0
  for (let i = first + 1; i <= last; i++) {
    u[i - first] = u[i - first - 1] + hypot2(pts[i].x - pts[i - 1].x, pts[i].y - pts[i - 1].y)
  }
  const total = u[last - first]
  if (total > 1e-9) {
    for (let i = 1; i <= last - first; i++) u[i] /= total
  } else {
    const denom = Math.max(1, last - first)
    for (let i = 1; i <= last - first; i++) u[i] = i / denom
  }
  return u
}

function generateBezier(
  pts: readonly Vec2[],
  first: number,
  last: number,
  uPrime: readonly number[],
  tHat1: Vec2,
  tHat2: Vec2,
): [Vec2, Vec2, Vec2, Vec2] {
  const p0 = pts[first]
  const p3 = pts[last]
  const nPts = last - first + 1

  let c00 = 0
  let c01 = 0
  let c11 = 0
  let x0 = 0
  let x1 = 0

  for (let i = 0; i < nPts; i++) {
    const u = uPrime[i]
    const m = 1 - u
    const b0 = m * m * m
    const b1 = 3 * m * m * u
    const b2 = 3 * m * u * u
    const b3 = u * u * u

    const a1x = tHat1.x * b1
    const a1y = tHat1.y * b1
    const a2x = tHat2.x * b2
    const a2y = tHat2.y * b2

    c00 += a1x * a1x + a1y * a1y
    c01 += a1x * a2x + a1y * a2y
    c11 += a2x * a2x + a2y * a2y

    const tmpX = pts[first + i].x - (p0.x * (b0 + b1) + p3.x * (b2 + b3))
    const tmpY = pts[first + i].y - (p0.y * (b0 + b1) + p3.y * (b2 + b3))
    x0 += a1x * tmpX + a1y * tmpY
    x1 += a2x * tmpX + a2y * tmpY
  }

  const detC0C1 = c00 * c11 - c01 * c01
  let alphaL = 0
  let alphaR = 0
  if (Math.abs(detC0C1) > 1e-12) {
    alphaL = (x0 * c11 - x1 * c01) / detC0C1
    alphaR = (c00 * x1 - c01 * x0) / detC0C1
  }

  const segLength = hypot2(p3.x - p0.x, p3.y - p0.y)
  const epsilon = 1e-6 * segLength
  if (alphaL < epsilon || alphaR < epsilon || alphaL > segLength * 2 || alphaR > segLength * 2) {
    const dist = segLength / 3
    return [
      p0,
      { x: p0.x + tHat1.x * dist, y: p0.y + tHat1.y * dist },
      { x: p3.x + tHat2.x * dist, y: p3.y + tHat2.y * dist },
      p3,
    ]
  }
  return [
    p0,
    { x: p0.x + tHat1.x * alphaL, y: p0.y + tHat1.y * alphaL },
    { x: p3.x + tHat2.x * alphaR, y: p3.y + tHat2.y * alphaR },
    p3,
  ]
}

function computeMaxError(
  pts: readonly Vec2[],
  first: number,
  last: number,
  bez: readonly [Vec2, Vec2, Vec2, Vec2],
  u: readonly number[],
): { maxDistSq: number; splitPoint: number } {
  let maxDistSq = 0
  let splitPoint = Math.floor((last - first + 1) / 2) + first
  for (let i = first + 1; i < last; i++) {
    const p = evalCubic(bez[0], bez[1], bez[2], bez[3], u[i - first])
    const dx = p.x - pts[i].x
    const dy = p.y - pts[i].y
    const distSq = dx * dx + dy * dy
    if (distSq >= maxDistSq) {
      maxDistSq = distSq
      splitPoint = i
    }
  }
  return { maxDistSq, splitPoint }
}

function reparameterize(
  pts: readonly Vec2[],
  first: number,
  last: number,
  u: readonly number[],
  bez: readonly [Vec2, Vec2, Vec2, Vec2],
): number[] {
  const out = new Array<number>(last - first + 1)
  out[0] = 0
  out[last - first] = 1
  for (let i = first + 1; i < last; i++) {
    const ui = u[i - first]
    const q = evalCubic(bez[0], bez[1], bez[2], bez[3], ui)
    const q1 = evalCubicD1(bez[0], bez[1], bez[2], bez[3], ui)
    const q2 = evalCubicD2(bez[0], bez[1], bez[2], bez[3], ui)
    const dx = q.x - pts[i].x
    const dy = q.y - pts[i].y
    const num = dx * q1.x + dy * q1.y
    const den = q1.x * q1.x + q1.y * q1.y + dx * q2.x + dy * q2.y
    out[i - first] = Math.abs(den) > 1e-12 ? clamp(ui - num / den, 0, 1) : ui
  }
  return out
}

function computeLeftTangent(pts: readonly Vec2[], first: number, last: number): Vec2 {
  for (let i = first + 1; i <= last; i++) {
    const dx = pts[i].x - pts[first].x
    const dy = pts[i].y - pts[first].y
    if (dx * dx + dy * dy > 1e-10) {
      // One-sided 2nd-order finite difference clamped to first chord hemisphere to avoid overshoot
      if (i + 1 <= last) {
        const qx = -3 * pts[first].x + 4 * pts[i].x - pts[i + 1].x
        const qy = -3 * pts[first].y + 4 * pts[i].y - pts[i + 1].y
        if (qx * dx + qy * dy > 0 && qx * qx + qy * qy > 1e-10) {
          return normalizeVec(qx, qy, dx, dy)
        }
      }
      return normalizeVec(dx, dy, 0, 1)
    }
  }
  return { x: 0, y: 1 }
}

function computeRightTangent(pts: readonly Vec2[], first: number, last: number): Vec2 {
  for (let i = last - 1; i >= first; i--) {
    const dx = pts[i].x - pts[last].x
    const dy = pts[i].y - pts[last].y
    if (dx * dx + dy * dy > 1e-10) {
      if (i - 1 >= first) {
        const qx = -3 * pts[last].x + 4 * pts[i].x - pts[i - 1].x
        const qy = -3 * pts[last].y + 4 * pts[i].y - pts[i - 1].y
        if (qx * dx + qy * dy > 0 && qx * qx + qy * qy > 1e-10) {
          return normalizeVec(qx, qy, dx, dy)
        }
      }
      return normalizeVec(dx, dy, 0, -1)
    }
  }
  return { x: 0, y: -1 }
}

function computeCenterTangent(pts: readonly Vec2[], center: number): Vec2 {
  const v1x = pts[center - 1].x - pts[center].x
  const v1y = pts[center - 1].y - pts[center].y
  const v2x = pts[center].x - pts[center + 1].x
  const v2y = pts[center].y - pts[center + 1].y
  return normalizeVec((v1x + v2x) * 0.5, (v1y + v2y) * 0.5, v1x, v1y)
}

function fitCubicRange(
  pts: readonly Vec2[],
  first: number,
  last: number,
  tHat1: Vec2,
  tHat2: Vec2,
  errorSq: number,
  out: BackdropCubic[],
  depth: number,
  checkDeadline: () => void,
): void {
  checkDeadline()
  const nPts = last - first + 1
  if (nPts === 2) {
    const p0 = pts[first]
    const p3 = pts[last]
    const dist = hypot2(p3.x - p0.x, p3.y - p0.y) / 3
    out.push({
      c1x: p0.x + tHat1.x * dist,
      c1y: p0.y + tHat1.y * dist,
      c2x: p3.x + tHat2.x * dist,
      c2y: p3.y + tHat2.y * dist,
      x: p3.x,
      y: p3.y,
    })
    return
  }

  let u = chordLengthParameterize(pts, first, last)
  let bez = generateBezier(pts, first, last, u, tHat1, tHat2)
  let err = computeMaxError(pts, first, last, bez, u)

  if (err.maxDistSq < errorSq || depth >= 10) {
    out.push({
      c1x: bez[1].x, c1y: bez[1].y,
      c2x: bez[2].x, c2y: bez[2].y,
      x: bez[3].x, y: bez[3].y,
    })
    return
  }

  const iterErrorSq = errorSq * 4
  if (err.maxDistSq < iterErrorSq) {
    for (let iter = 0; iter < 4; iter++) {
      u = reparameterize(pts, first, last, u, bez)
      bez = generateBezier(pts, first, last, u, tHat1, tHat2)
      err = computeMaxError(pts, first, last, bez, u)
      if (err.maxDistSq < errorSq) {
        out.push({
          c1x: bez[1].x, c1y: bez[1].y,
          c2x: bez[2].x, c2y: bez[2].y,
          x: bez[3].x, y: bez[3].y,
        })
        return
      }
    }
  }

  const split = Math.max(first + 1, Math.min(last - 1, err.splitPoint))
  const tHatCenter = computeCenterTangent(pts, split)
  fitCubicRange(pts, first, split, tHat1, tHatCenter, errorSq, out, depth + 1, checkDeadline)
  fitCubicRange(pts, split, last, { x: -tHatCenter.x, y: -tHatCenter.y }, tHat2, errorSq, out, depth + 1, checkDeadline)
}

function fitSmoothChain(pts: readonly Vec2[], tolerance: number, checkDeadline: () => void): BackdropCubic[] {
  if (pts.length < 2) return []
  const out: BackdropCubic[] = []
  const tHat1 = computeLeftTangent(pts, 0, pts.length - 1)
  const tHat2 = computeRightTangent(pts, 0, pts.length - 1)
  fitCubicRange(pts, 0, pts.length - 1, tHat1, tHat2, tolerance * tolerance, out, 0, checkDeadline)
  return out
}

// ============================================================================
// Piecewise Function Compiler
// ============================================================================

interface CompiledSegment {
  readonly empty: boolean
  readonly startT: number
  readonly endT: number
  readonly dx: CompiledExpr | null
  readonly dy: CompiledExpr | null
  readonly samples: number
}

interface CompiledGroup {
  readonly group: BeamGroup
  readonly spine: GuideSpine
  readonly opacity: CompiledExpr
  readonly segments: readonly CompiledSegment[]
  readonly effectiveJoins: readonly JoinMode[]
  readonly smoothDeltas: readonly number[]
}

class CompileAbort extends Error {
  readonly detail: BackdropCompileError
  constructor(detail: BackdropCompileError) {
    super(detail.message)
    this.detail = detail
  }
}

function quinticSmoothstep(r: number): number {
  const c = clamp(r, 0, 1)
  return c * c * c * (c * (c * 6 - 15) + 10)
}

function splitSculptChainAtCorners(chain: readonly SculptVertex[]): Vec2[][] {
  if (chain.length < 2) return []
  const spans: Vec2[][] = []
  let cur: Vec2[] = [{ x: chain[0].x, y: chain[0].y }]
  for (let i = 1; i < chain.length; i++) {
    const pt: Vec2 = { x: chain[i].x, y: chain[i].y }
    cur.push(pt)
    if (chain[i].corner && i < chain.length - 1) {
      if (cur.length >= 2) spans.push(cur)
      cur = [pt]
    }
  }
  if (cur.length >= 2) spans.push(cur)
  return spans
}

function simplifySpanRDP(pts: readonly Vec2[], epsilon: number): Vec2[] {
  const n = pts.length
  if (n <= 2 || epsilon <= 0) return pts as Vec2[]
  const epsSq = epsilon * epsilon
  const keep = new Uint8Array(n)
  keep[0] = 1
  keep[n - 1] = 1
  const stack: number[] = [0, n - 1]

  while (stack.length >= 2) {
    const end = stack.pop()!
    const start = stack.pop()!
    if (end - start <= 1) continue
    const ax = pts[start].x
    const ay = pts[start].y
    const abx = pts[end].x - ax
    const aby = pts[end].y - ay
    const abLenSq = abx * abx + aby * aby
    let maxDistSq = 0
    let splitIdx = -1
    for (let i = start + 1; i < end; i++) {
      const pax = pts[i].x - ax
      const pay = pts[i].y - ay
      let distSq: number
      if (abLenSq <= 1e-9) {
        distSq = pax * pax + pay * pay
      } else {
        const cross = pax * aby - pay * abx
        distSq = (cross * cross) / abLenSq
      }
      if (distSq > maxDistSq) {
        maxDistSq = distSq
        splitIdx = i
      }
    }
    if (splitIdx !== -1 && maxDistSq > epsSq) {
      keep[splitIdx] = 1
      stack.push(start, splitIdx, splitIdx, end)
    }
  }

  const out: Vec2[] = []
  for (let i = 0; i < n; i++) {
    if (keep[i]) out.push(pts[i])
  }
  return out
}

function compileSculptBackdrop(
  source: BackdropSource,
  startedAt: number,
  checkDeadline: () => void,
): BackdropCompileResult {
  const sculpt = source.sculpt
  if (!sculpt) {
    throw new CompileAbort({
      code: 'INVALID_SOURCE',
      message: 'Sculpt configuration is missing.',
    })
  }

  const beams = evaluateSculptBeams(sculpt)
  let totalSamples = 0
  for (const beam of beams) {
    for (const chain of beam.chains) totalSamples += chain.length
  }
  if (beams.length === 0 || totalSamples < 2) {
    throw new CompileAbort({
      code: 'EMPTY_GEOMETRY',
      message: 'All sculpted lines were erased; undo or adjust base lines.',
    })
  }

  // Pre-split chains at C^0 corners once so retries never redo topology work
  const preSplitBeams = beams.map(beam => ({
    opacityWeight: Math.round(clamp(beam.opacityWeight, 0.05, 1) * 255),
    chains: beam.chains
      .filter(chain => chain.length >= 2)
      .map(chain => ({
        startX: chain[0].x,
        startY: chain[0].y,
        spans: splitSculptChainAtCorners(chain),
      })),
  }))

  const baseTol = clamp(source.tolerance, 0.25, 4)
  // Scale starting tolerance smoothly for high beam density to stay inside the 420-cubic budget on pass 1
  const beamDensityScale = beams.length > 24 ? 1.55 : beams.length > 16 ? 1.15 : 1.0
  const startTol = Math.min(4.0, baseTol * beamDensityScale)
  const tolerancePasses: Array<{ tol: number; rdp: number }> = [
    { tol: startTol, rdp: 0 },
    { tol: Math.max(startTol * 1.75, 1.35), rdp: 0.45 },
    { tol: 2.4, rdp: 0.9 },
    { tol: 4.0, rdp: 1.5 },
    { tol: 6.5, rdp: 2.3 },
    { tol: 10.5, rdp: 3.4 },
  ]

  let lastBudgetError: BackdropCompileError | null = null

  for (let pi = 0; pi < tolerancePasses.length; pi++) {
    const { tol, rdp } = tolerancePasses[pi]
    checkDeadline()
    const paths: BackdropPackPathInput[] = []
    let totalSubpaths = 0
    let totalCubics = 0
    let overBudget = false

    for (let bi = 0; bi < preSplitBeams.length; bi++) {
      const beam = preSplitBeams[bi]
      const subpaths: BackdropSubpath[] = []
      for (let ci = 0; ci < beam.chains.length; ci++) {
        const chain = beam.chains[ci]
        const cubics: BackdropCubic[] = []
        for (let si = 0; si < chain.spans.length; si++) {
          const span = rdp > 0 ? simplifySpanRDP(chain.spans[si], rdp) : chain.spans[si]
          const fitted = fitSmoothChain(span, tol, checkDeadline)
          for (let k = 0; k < fitted.length; k++) cubics.push(fitted[k])
        }
        if (cubics.length === 0) continue
        if (cubics.length > MAX_CUBICS_PER_SUBPATH) {
          overBudget = true
          lastBudgetError = {
            code: 'BUDGET_EXCEEDED',
            message: `Subpath cubic count (${cubics.length}) exceeds ${MAX_CUBICS_PER_SUBPATH}.`,
          }
          break
        }
        totalSubpaths++
        totalCubics += cubics.length
        if (totalSubpaths > MAX_TOTAL_SUBPATHS || totalCubics > MAX_TOTAL_CUBICS) {
          overBudget = true
          lastBudgetError = {
            code: 'BUDGET_EXCEEDED',
            message: `Geometry exceeds vector budget (${totalCubics}/${MAX_TOTAL_CUBICS} cubics, ${totalSubpaths}/${MAX_TOTAL_SUBPATHS} subpaths).`,
          }
          break
        }
        subpaths.push({ startX: chain.startX, startY: chain.startY, cubics })
      }
      if (overBudget) break
      if (subpaths.length > 0) {
        paths.push({ opacityWeight: beam.opacityWeight, subpaths })
      }
    }

    if (overBudget) continue
    if (paths.length === 0) {
      throw new CompileAbort({
        code: 'EMPTY_GEOMETRY',
        message: 'All sculpted lines were erased; undo or adjust base lines.',
      })
    }

    try {
      const bakedPack = encodeBackdropPack({
        tone: source.tone,
        intensity: Math.round(clamp(source.intensity, 0.3, 1) * 255),
        mobileViewBox: source.mobileViewBox,
        paths,
      })
      const elapsedMs = (typeof performance !== 'undefined' ? performance.now() : Date.now()) - startedAt
      return {
        ok: true,
        bakedPack,
        stats: {
          byteLength: bakedPack.byteLength,
          maxBytes: WireLimits.ArticleBackdropPackBytes,
          pathCount: paths.length,
          subpathCount: totalSubpaths,
          cubicCount: totalCubics,
          sampleCount: totalSamples,
          elapsedMs,
        },
      }
    } catch (err) {
      if (err instanceof ProtocolError) {
        lastBudgetError = { code: 'PACK_TOO_LARGE', message: err.message }
        continue
      }
      throw err
    }
  }

  throw new CompileAbort(
    lastBudgetError ?? {
      code: 'PACK_TOO_LARGE',
      message: 'Sculpted geometry exceeds the 5 KB binary pack budget; reduce line count or simplify strokes.',
    },
  )
}

export function compileBackdropSource(
  rawSource: BackdropSource,
  options?: { deadlineMs?: number },
): BackdropCompileResult {
  const startedAt = typeof performance !== 'undefined' ? performance.now() : Date.now()
  const deadlineMs = options?.deadlineMs ?? DEFAULT_DEADLINE_MS
  let checkCounter = 0

  const checkDeadline = () => {
    if ((++checkCounter & 63) !== 0) return
    const now = typeof performance !== 'undefined' ? performance.now() : Date.now()
    if (now - startedAt > deadlineMs) {
      throw new CompileAbort({
        code: 'TIMEOUT',
        message: `Compilation exceeded ${deadlineMs}ms safety budget.`,
      })
    }
  }

  try {
    const source = normalizeBackdropSource(rawSource)
    if (!source) {
      throw new CompileAbort({
        code: 'INVALID_SOURCE',
        message: 'Backdrop source schema is invalid.',
      })
    }

    if (source.mode === 'sculpt' && source.sculpt) {
      return compileSculptBackdrop(source, startedAt, checkDeadline)
    }

    let totalBeams = 0
    for (const g of source.groups) totalBeams += g.beamCount
    if (totalBeams < 1 || totalBeams > BACKDROP_MAX_TOTAL_BEAMS) {
      throw new CompileAbort({
        code: 'BUDGET_EXCEEDED',
        message: `Total beams (${totalBeams}) must be between 1 and ${BACKDROP_MAX_TOTAL_BEAMS}.`,
      })
    }

    // 1. Parse and validate all AST expressions up front
    const compiledGroups: CompiledGroup[] = []
    for (const group of source.groups) {
      const spine = buildGuideSpine(group.anchors)
      let opacity: CompiledExpr
      try {
        opacity = compileExpression(group.opacityExpr || '1')
      } catch (err) {
        if (err instanceof ExprError) {
          throw new CompileAbort({
            code: err.code,
            message: err.message,
            groupId: group.id,
            field: 'opacityExpr',
            column: err.column,
          })
        }
        throw err
      }

      const segCount = group.segments.length
      const segments: CompiledSegment[] = []
      for (let si = 0; si < segCount; si++) {
        const seg = group.segments[si]
        const startT = si === 0 ? 0 : group.boundaries[si - 1].t
        const endT = si === segCount - 1 ? 1 : group.boundaries[si].t
        const segLen = endT - startT
        const defaultSamples = Math.max(16, Math.min(240, Math.round(segLen * 180)))
        const samples = seg.samples ?? defaultSamples

        if (seg.empty) {
          segments.push({ empty: true, startT, endT, dx: null, dy: null, samples: 0 })
          continue
        }

        let dxExpr: CompiledExpr
        let dyExpr: CompiledExpr
        try {
          dxExpr = compileExpression(seg.dx)
        } catch (err) {
          if (err instanceof ExprError) {
            throw new CompileAbort({
              code: err.code,
              message: err.message,
              groupId: group.id,
              segmentIndex: si,
              field: 'dx',
              column: err.column,
            })
          }
          throw err
        }
        try {
          dyExpr = compileExpression(seg.dy.trim() ? seg.dy : '0')
        } catch (err) {
          if (err instanceof ExprError) {
            throw new CompileAbort({
              code: err.code,
              message: err.message,
              groupId: group.id,
              segmentIndex: si,
              field: 'dy',
              column: err.column,
            })
          }
          throw err
        }
        segments.push({ empty: false, startT, endT, dx: dxExpr, dy: dyExpr, samples })
      }

      // Compute effective joins (touching empty segment forces jump) and clamped C2 smooth deltas
      const effectiveJoins: JoinMode[] = []
      const smoothDeltas: number[] = []
      for (let bi = 0; bi < group.boundaries.length; bi++) {
        const left = segments[bi]
        const right = segments[bi + 1]
        const b = group.boundaries[bi]
        const eff: JoinMode = left.empty || right.empty ? 'jump' : b.join
        effectiveJoins.push(eff)
        if (eff === 'smooth') {
          const maxDelta = 0.45 * Math.min(left.endT - left.startT, right.endT - right.startT)
          smoothDeltas.push(Math.max(1e-4, Math.min(b.smoothDelta, maxDelta)))
        } else {
          smoothDeltas.push(0)
        }
      }

      compiledGroups.push({ group, spine, opacity, segments, effectiveJoins, smoothDeltas })
    }

    // 2. Sample & fit each beam across all groups
    let totalSamples = 0
    let totalSubpaths = 0
    let totalCubics = 0
    const paths: BackdropPackPathInput[] = []

    for (const cg of compiledGroups) {
      const { group, spine, opacity, segments, effectiveJoins, smoothDeltas } = cg
      const n = group.beamCount
      const anchors = spine.anchors
      const anchorCount = anchors.length

      const sxFn = (t: number) => spine.eval(t).x
      const syFn = (t: number) => spine.eval(t).y
      const txFn = (t: number) => spine.eval(t).tx
      const tyFn = (t: number) => spine.eval(t).ty
      const nxFn = (t: number) => spine.eval(t).nx
      const nyFn = (t: number) => spine.eval(t).ny
      const axFn = (k: number) => anchors[clamp(Math.round(k), 0, anchorCount - 1)].x
      const ayFn = (k: number) => anchors[clamp(Math.round(k), 0, anchorCount - 1)].y

      for (let i = 0; i < n; i++) {
        const u = n > 1 ? i / (n - 1) : 0.5
        const v = n > 1 ? 2 * u - 1 : 0

        const makeEnv = (t: number, s: number): EvalEnv => ({
          t, s, i, n, u, v,
          sx: sxFn, sy: syFn, tx: txFn, ty: tyFn, nx: nxFn, ny: nyFn, ax: axFn, ay: ayFn,
        })

        let opacityWeight: number
        try {
          const alpha = opacity.evaluate(makeEnv(0, 0))
          opacityWeight = Math.max(1, Math.min(255, Math.round(clamp(alpha, 0.02, 1) * 255)))
        } catch (err) {
          if (err instanceof ExprError) {
            throw new CompileAbort({
              code: err.code,
              message: err.message,
              groupId: group.id,
              field: 'opacityExpr',
              column: err.column,
            })
          }
          throw err
        }

        const evalSegmentRaw = (segIdx: number, t: number): Vec2 => {
          const seg = segments[segIdx]
          const s = (t - seg.startT) / Math.max(1e-9, seg.endT - seg.startT)
          const env = makeEnv(t, s)
          let dx: number
          let dy: number
          try {
            dx = seg.dx!.evaluate(env)
          } catch (err) {
            if (err instanceof ExprError) {
              throw new CompileAbort({
                code: err.code,
                message: err.message,
                groupId: group.id,
                segmentIndex: segIdx,
                field: 'dx',
                column: err.column,
              })
            }
            throw err
          }
          try {
            dy = seg.dy!.evaluate(env)
          } catch (err) {
            if (err instanceof ExprError) {
              throw new CompileAbort({
                code: err.code,
                message: err.message,
                groupId: group.id,
                segmentIndex: segIdx,
                field: 'dy',
                column: err.column,
              })
            }
            throw err
          }
          const sp = spine.eval(t)
          if (group.frame === 'spine') {
            return {
              x: sp.x + dx * sp.nx + dy * sp.tx,
              y: sp.y + dx * sp.ny + dy * sp.ty,
            }
          }
          return { x: sp.x + dx, y: sp.y + dy }
        }

        // Cumulative C0 (sharp) auto-alignment offsets: preserves exact left/right tangents and welded corners!
        const offsetX = new Array<number>(segments.length).fill(0)
        const offsetY = new Array<number>(segments.length).fill(0)
        for (let si = 1; si < segments.length; si++) {
          if (!segments[si].empty && effectiveJoins[si - 1] === 'sharp') {
            const tk = segments[si].startT
            const prevEnd = evalSegmentRaw(si - 1, tk)
            const nextStart = evalSegmentRaw(si, tk)
            offsetX[si] = prevEnd.x + offsetX[si - 1] - nextStart.x
            offsetY[si] = prevEnd.y + offsetY[si - 1] - nextStart.y
          }
        }

        const evalSegmentAligned = (segIdx: number, t: number): Vec2 => {
          const raw = evalSegmentRaw(segIdx, t)
          return { x: raw.x + offsetX[segIdx], y: raw.y + offsetY[segIdx] }
        }

        const evalPiecewise = (segIdx: number, t: number): Vec2 => {
          // Check left C2 smooth zone [startT, startT + deltaLeft]
          if (segIdx > 0 && effectiveJoins[segIdx - 1] === 'smooth') {
            const tk = segments[segIdx].startT
            const d = smoothDeltas[segIdx - 1]
            if (t >= tk - d && t <= tk + d) {
              const w = quinticSmoothstep((t - (tk - d)) / (2 * d))
              const a = evalSegmentAligned(segIdx - 1, t)
              const b = evalSegmentAligned(segIdx, t)
              return { x: a.x + (b.x - a.x) * w, y: a.y + (b.y - a.y) * w }
            }
          }
          // Check right C2 smooth zone [endT - deltaRight, endT]
          if (segIdx < segments.length - 1 && effectiveJoins[segIdx] === 'smooth') {
            const tk = segments[segIdx].endT
            const d = smoothDeltas[segIdx]
            if (t >= tk - d && t <= tk + d) {
              const w = quinticSmoothstep((t - (tk - d)) / (2 * d))
              const a = evalSegmentAligned(segIdx, t)
              const b = evalSegmentAligned(segIdx + 1, t)
              return { x: a.x + (b.x - a.x) * w, y: a.y + (b.y - a.y) * w }
            }
          }
          return evalSegmentAligned(segIdx, t)
        }

        // Build disjoint subpaths (split on jump/gap) and smooth chains within subpaths (split on sharp C0)
        const subpaths: BackdropSubpath[] = []
        let currentSubpathChains: Vec2[][] = []
        let currentChain: Vec2[] = []

        const flushSubpath = () => {
          if (currentChain.length >= 2) {
            currentSubpathChains.push(currentChain)
          }
          currentChain = []
          if (currentSubpathChains.length === 0) return

          const cubics: BackdropCubic[] = []
          for (const chain of currentSubpathChains) {
            const fitted = fitSmoothChain(chain, source.tolerance, checkDeadline)
            for (const c of fitted) cubics.push(c)
          }
          const start = currentSubpathChains[0][0]
          currentSubpathChains = []

          if (cubics.length > 0) {
            if (cubics.length > MAX_CUBICS_PER_SUBPATH) {
              throw new CompileAbort({
                code: 'BUDGET_EXCEEDED',
                message: `Subpath cubic count (${cubics.length}) exceeds ${MAX_CUBICS_PER_SUBPATH}.`,
                groupId: group.id,
              })
            }
            totalSubpaths++
            totalCubics += cubics.length
            if (totalSubpaths > MAX_TOTAL_SUBPATHS || totalCubics > MAX_TOTAL_CUBICS) {
              throw new CompileAbort({
                code: 'BUDGET_EXCEEDED',
                message: `Geometry exceeds vector budget (${totalCubics}/${MAX_TOTAL_CUBICS} cubics, ${totalSubpaths}/${MAX_TOTAL_SUBPATHS} subpaths).`,
                groupId: group.id,
              })
            }
            subpaths.push({ startX: start.x, startY: start.y, cubics })
          }
        }

        for (let si = 0; si < segments.length; si++) {
          const seg = segments[si]
          if (seg.empty) {
            flushSubpath()
            continue
          }

          const prevJoin: JoinMode = si === 0 ? 'jump' : effectiveJoins[si - 1]
          if (si > 0 && prevJoin === 'jump') {
            flushSubpath()
          } else if (si > 0 && prevJoin === 'sharp') {
            // Settle exact C0 vertex & left tangent, then begin a fresh smooth chain at the same vertex
            if (currentChain.length >= 2) {
              currentSubpathChains.push(currentChain)
            }
            currentChain = []
          }

          const steps = seg.samples
          totalSamples += steps + 1
          if (totalSamples > MAX_TOTAL_SAMPLES) {
            throw new CompileAbort({
              code: 'BUDGET_EXCEEDED',
              message: `Total sample count exceeds ${MAX_TOTAL_SAMPLES} vertex limit.`,
              groupId: group.id,
              segmentIndex: si,
            })
          }

          // When continuing smoothly across a C2 boundary, skip duplicate start point at t_k
          const startStep = (si > 0 && prevJoin === 'smooth' && currentChain.length > 0) ? 1 : 0
          for (let k = startStep; k <= steps; k++) {
            checkDeadline()
            const t = k === 0 ? seg.startT : k === steps ? seg.endT : seg.startT + ((seg.endT - seg.startT) * k) / steps
            currentChain.push(evalPiecewise(si, t))
          }
        }
        flushSubpath()

        if (subpaths.length > 0) {
          paths.push({ opacityWeight, subpaths })
        }
      }
    }

    if (paths.length === 0) {
      throw new CompileAbort({
        code: 'EMPTY_GEOMETRY',
        message: 'All segments are empty; add at least one active waveform segment.',
      })
    }

    let bakedPack: Uint8Array
    try {
      bakedPack = encodeBackdropPack({
        tone: source.tone,
        intensity: Math.round(clamp(source.intensity, 0.3, 1) * 255),
        mobileViewBox: source.mobileViewBox,
        paths,
      })
    } catch (err) {
      if (err instanceof ProtocolError) {
        throw new CompileAbort({
          code: 'PACK_TOO_LARGE',
          message: err.message,
        })
      }
      throw err
    }

    const elapsedMs = (typeof performance !== 'undefined' ? performance.now() : Date.now()) - startedAt
    return {
      ok: true,
      bakedPack,
      stats: {
        byteLength: bakedPack.byteLength,
        maxBytes: WireLimits.ArticleBackdropPackBytes,
        pathCount: paths.length,
        subpathCount: totalSubpaths,
        cubicCount: totalCubics,
        sampleCount: totalSamples,
        elapsedMs,
      },
    }
  } catch (err) {
    const elapsedMs = (typeof performance !== 'undefined' ? performance.now() : Date.now()) - startedAt
    if (err instanceof CompileAbort) {
      return { ok: false, error: err.detail, elapsedMs }
    }
    return {
      ok: false,
      error: {
        code: 'INVALID_SOURCE',
        message: err instanceof Error ? err.message : 'Backdrop compilation failed.',
      },
      elapsedMs,
    }
  }
}
