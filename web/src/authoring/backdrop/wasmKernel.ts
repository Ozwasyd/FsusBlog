import { WireLimits } from '../../../contracts/wire.generated.ts'
import { instantiateBackdropWasm, type BackdropWasmExports } from './backdrop-kernel.generated.ts'
import type { SculptPreviewPath } from './sculpt.ts'
import {
  normalizeBackdropSource,
  type BackdropCompileError,
  type BackdropCompileResult,
  type BackdropSource,
  type SculptConfig,
  type SculptOp,
} from './types.ts'

const BSC1_MAGIC = 0x31435342
const BFC1_MAGIC = 0x31434642
const BSP1_MAGIC = 0x31505342

const STATUS_TO_CODE: Readonly<Record<number, BackdropCompileError['code']>> = {
  1: 'INVALID_SOURCE',
  2: 'SYNTAX_ERROR',
  3: 'UNKNOWN_IDENT',
  4: 'UNKNOWN_FUNC',
  5: 'BAD_ARITY',
  6: 'EXPR_TOO_COMPLEX',
  7: 'DIV_BY_ZERO',
  8: 'NON_FINITE_VALUE',
  9: 'EMPTY_GEOMETRY',
  10: 'BUDGET_EXCEEDED',
  11: 'PACK_TOO_LARGE',
  12: 'TIMEOUT',
}

const FIELD_TO_NAME: Readonly<Record<number, 'dx' | 'dy' | 'opacityExpr'>> = {
  1: 'dx',
  2: 'dy',
  3: 'opacityExpr',
}

interface BackdropWasmRuntime {
  readonly exports: BackdropWasmExports
  readonly inPtr: number
  readonly inCap: number
  readonly outPtr: number
  readonly outCap: number
  readonly metaPtr: number
}

let wasmInitPromise: Promise<BackdropWasmRuntime | null> | null = null
let wasmRuntime: BackdropWasmRuntime | null = null
const textEncoder = new TextEncoder()

export function isBackdropWasmReady(): boolean {
  return wasmRuntime !== null
}

export function initBackdropWasm(): Promise<boolean> {
  if (wasmRuntime) return Promise.resolve(true)
  if (!wasmInitPromise) {
    wasmInitPromise = (async () => {
      if (typeof WebAssembly === 'undefined') return null
      try {
        const exports = await instantiateBackdropWasm()
        const rt: BackdropWasmRuntime = {
          exports,
          inPtr: exports.bk_in_ptr() >>> 0,
          inCap: exports.bk_in_cap() >>> 0,
          outPtr: exports.bk_out_ptr() >>> 0,
          outCap: exports.bk_out_cap() >>> 0,
          metaPtr: exports.bk_meta_ptr() >>> 0,
        }
        wasmRuntime = rt
        return rt
      } catch {
        return null
      }
    })()
  }
  return wasmInitPromise.then(rt => rt !== null)
}

function writeSculptOp(view: DataView, pos: number, op: SculptOp): number {
  const mirror = op.mirror ? 1 : 0
  switch (op.kind) {
    case 'push':
      view.setUint8(pos, 0)
      view.setUint8(pos + 1, mirror)
      view.setUint16(pos + 2, op.points.length, true)
      view.setFloat32(pos + 4, op.radius, true)
      view.setFloat32(pos + 8, op.strength, true)
      pos += 12
      for (const p of op.points) {
        view.setFloat32(pos, p.x, true)
        view.setFloat32(pos + 4, p.y, true)
        pos += 8
      }
      return pos
    case 'pinch':
      view.setUint8(pos, 1)
      view.setUint8(pos + 1, mirror)
      view.setUint16(pos + 2, op.points.length, true)
      view.setFloat32(pos + 4, op.radius, true)
      view.setFloat32(pos + 8, op.strength, true)
      pos += 12
      for (const p of op.points) {
        view.setFloat32(pos, p.x, true)
        view.setFloat32(pos + 4, p.y, true)
        pos += 8
      }
      return pos
    case 'fold':
      view.setUint8(pos, 2)
      view.setUint8(pos + 1, mirror)
      view.setUint16(pos + 2, 0, true)
      view.setFloat32(pos + 4, op.x1, true)
      view.setFloat32(pos + 8, op.y1, true)
      view.setFloat32(pos + 12, op.x2, true)
      view.setFloat32(pos + 16, op.y2, true)
      view.setFloat32(pos + 20, op.shiftX, true)
      view.setFloat32(pos + 24, op.shiftY, true)
      view.setFloat32(pos + 28, op.span, true)
      view.setFloat32(pos + 32, op.reach, true)
      return pos + 36
    case 'slice':
      view.setUint8(pos, 3)
      view.setUint8(pos + 1, mirror)
      view.setUint16(pos + 2, 0, true)
      view.setFloat32(pos + 4, op.x1, true)
      view.setFloat32(pos + 8, op.y1, true)
      view.setFloat32(pos + 12, op.x2, true)
      view.setFloat32(pos + 16, op.y2, true)
      view.setFloat32(pos + 20, op.shiftX, true)
      view.setFloat32(pos + 24, op.shiftY, true)
      view.setFloat32(pos + 28, op.gap, true)
      view.setFloat32(pos + 32, op.reach, true)
      return pos + 36
    case 'ripple':
      view.setUint8(pos, 4)
      view.setUint8(pos + 1, mirror)
      view.setUint16(pos + 2, op.points.length, true)
      view.setFloat32(pos + 4, op.radius, true)
      view.setFloat32(pos + 8, op.amplitude, true)
      view.setFloat32(pos + 12, op.wavelength, true)
      pos += 16
      for (const p of op.points) {
        view.setFloat32(pos, p.x, true)
        view.setFloat32(pos + 4, p.y, true)
        pos += 8
      }
      return pos
    case 'void':
      view.setUint8(pos, 5)
      view.setUint8(pos + 1, mirror)
      view.setUint16(pos + 2, op.points.length, true)
      view.setFloat32(pos + 4, op.radius, true)
      pos += 8
      for (const p of op.points) {
        view.setFloat32(pos, p.x, true)
        view.setFloat32(pos + 4, p.y, true)
        pos += 8
      }
      return pos
  }
}

function encodeSculptToWasm(
  rt: BackdropWasmRuntime,
  cfg: SculptConfig,
  tone: 'neutral' | 'academic-blue',
  intensity: number,
  tolerance: number,
  mobileViewBox: readonly [number, number, number, number],
): number {
  const view = new DataView(rt.exports.memory.buffer, rt.inPtr, rt.inCap)
  const skel = cfg.skeleton === 'dual-arc' ? 1 : cfg.skeleton === 'right-wing' ? 2 : cfg.skeleton === 'diagonal-rain' ? 3 : 0
  const spacing = cfg.spacing === 'inner-dense' ? 1 : cfg.spacing === 'outer-dense' ? 2 : cfg.spacing === 'center-dense' ? 3 : 0
  const fade = cfg.fade === 'inner-fade' ? 1 : cfg.fade === 'outer-fade' ? 2 : cfg.fade === 'uniform' ? 3 : 0

  view.setUint32(0, BSC1_MAGIC, true)
  view.setUint8(4, skel)
  view.setUint8(5, cfg.linesPerWing)
  view.setUint8(6, spacing)
  view.setUint8(7, fade)
  view.setUint8(8, tone === 'academic-blue' ? 1 : 0)
  view.setUint8(9, cfg.mirrorDefault ? 1 : 0)
  view.setUint16(10, cfg.ops.length, true)
  view.setFloat32(12, cfg.wingWidth, true)
  view.setFloat32(16, cfg.wingMargin, true)
  view.setFloat32(20, intensity, true)
  view.setFloat32(24, tolerance, true)
  view.setUint16(28, mobileViewBox[0], true)
  view.setUint16(30, mobileViewBox[1], true)
  view.setUint16(32, mobileViewBox[2], true)
  view.setUint16(34, mobileViewBox[3], true)

  let pos = 36
  for (const op of cfg.ops) {
    if (pos + 600 > rt.inCap) return -1
    pos = writeSculptOp(view, pos, op)
  }
  return pos
}

function encodeFormulaToWasm(rt: BackdropWasmRuntime, src: BackdropSource): number {
  const buf = new Uint8Array(rt.exports.memory.buffer, rt.inPtr, rt.inCap)
  const view = new DataView(rt.exports.memory.buffer, rt.inPtr, rt.inCap)

  view.setUint32(0, BFC1_MAGIC, true)
  view.setUint8(4, src.tone === 'academic-blue' ? 1 : 0)
  view.setUint8(5, src.groups.length)
  view.setUint16(6, 0, true)
  view.setFloat32(8, src.intensity, true)
  view.setFloat32(12, src.tolerance, true)
  view.setUint16(16, src.mobileViewBox[0], true)
  view.setUint16(18, src.mobileViewBox[1], true)
  view.setUint16(20, src.mobileViewBox[2], true)
  view.setUint16(22, src.mobileViewBox[3], true)

  let pos = 24
  for (const g of src.groups) {
    const opBytes = textEncoder.encode(g.opacityExpr || '1')
    if (pos + 8 + opBytes.length + g.anchors.length * 8 + g.boundaries.length * 12 > rt.inCap) return -1
    view.setUint16(pos, g.beamCount, true)
    view.setUint8(pos + 2, g.frame === 'spine' ? 1 : 0)
    view.setUint8(pos + 3, g.anchors.length)
    view.setUint8(pos + 4, g.segments.length)
    view.setUint8(pos + 5, 0)
    view.setUint16(pos + 6, opBytes.length, true)
    pos += 8
    buf.set(opBytes, pos)
    pos += opBytes.length

    for (const a of g.anchors) {
      view.setFloat32(pos, a.x, true)
      view.setFloat32(pos + 4, a.y, true)
      pos += 8
    }
    for (const b of g.boundaries) {
      view.setFloat32(pos, b.t, true)
      view.setUint8(pos + 4, b.join === 'jump' ? 0 : b.join === 'smooth' ? 2 : 1)
      view.setUint8(pos + 5, 0)
      view.setUint16(pos + 6, 0, true)
      view.setFloat32(pos + 8, b.smoothDelta, true)
      pos += 12
    }
    for (const s of g.segments) {
      const dxBytes = textEncoder.encode(s.dx || '0')
      const dyBytes = textEncoder.encode(s.dy || '0')
      if (pos + 8 + dxBytes.length + dyBytes.length > rt.inCap) return -1
      view.setUint8(pos, s.empty ? 1 : 0)
      view.setUint8(pos + 1, 0)
      view.setUint16(pos + 2, s.samples ?? 0, true)
      view.setUint16(pos + 4, dxBytes.length, true)
      view.setUint16(pos + 6, dyBytes.length, true)
      pos += 8
      buf.set(dxBytes, pos)
      pos += dxBytes.length
      buf.set(dyBytes, pos)
      pos += dyBytes.length
    }
  }
  return pos
}

/** Reads BSP1 flat float buffer straight from Wasm Linear Memory and emits smooth Q/L SVG paths. */
function decodeBsp1ToSvgPaths(rt: BackdropWasmRuntime, byteLen: number): SculptPreviewPath[] | null {
  if (byteLen < 16) return null
  const view = new DataView(rt.exports.memory.buffer, rt.outPtr, byteLen)
  if (view.getUint32(0, true) !== BSP1_MAGIC) return null
  const beamCount = view.getUint32(4, true)
  let pos = 16
  const out: SculptPreviewPath[] = []

  for (let bi = 0; bi < beamCount; bi++) {
    const opacityWeight = view.getFloat32(pos, true)
    const chainCount = view.getUint32(pos + 4, true)
    pos += 8
    const segs: string[] = []
    for (let ci = 0; ci < chainCount; ci++) {
      const n = view.getUint32(pos, true)
      pos += 4
      if (n < 2) {
        pos += n * 12
        continue
      }
      const x0 = view.getFloat32(pos, true)
      const y0 = view.getFloat32(pos + 4, true)
      const parts: string[] = [`M${x0.toFixed(1)} ${y0.toFixed(1)}`]
      if (n === 2) {
        const x1 = view.getFloat32(pos + 12, true)
        const y1 = view.getFloat32(pos + 16, true)
        parts.push(`L${x1.toFixed(1)} ${y1.toFixed(1)}`)
      } else {
        for (let i = 1; i < n - 1; i++) {
          const pOff = pos + i * 12
          const cx = view.getFloat32(pOff, true)
          const cy = view.getFloat32(pOff + 4, true)
          const cCorner = view.getUint32(pOff + 8, true) !== 0
          const nx = view.getFloat32(pOff + 12, true)
          const ny = view.getFloat32(pOff + 16, true)
          const nCorner = view.getUint32(pOff + 20, true) !== 0
          if (cCorner) {
            parts.push(`L${cx.toFixed(1)} ${cy.toFixed(1)}`)
          } else if (nCorner) {
            parts.push(`Q${cx.toFixed(1)} ${cy.toFixed(1)} ${nx.toFixed(1)} ${ny.toFixed(1)}`)
          } else {
            const mx = (cx + nx) * 0.5
            const my = (cy + ny) * 0.5
            parts.push(`Q${cx.toFixed(1)} ${cy.toFixed(1)} ${mx.toFixed(1)} ${my.toFixed(1)}`)
          }
        }
        const lOff = pos + (n - 1) * 12
        parts.push(`L${view.getFloat32(lOff, true).toFixed(1)} ${view.getFloat32(lOff + 4, true).toFixed(1)}`)
      }
      pos += n * 12
      segs.push(parts.join(''))
    }
    if (segs.length > 0) {
      out.push({ d: segs.join(' '), strokeOpacity: Number(opacityWeight.toFixed(3)) })
    }
  }
  return out
}

/** Commits the Sculpt base mesh inside Wasm Linear Memory for O(1-op) 120Hz incremental drag frames. */
export function sculptCommitBaseWasm(
  cfg: SculptConfig,
  tone: 'neutral' | 'academic-blue' = 'neutral',
  intensity = 0.92,
  tolerance = 0.65,
  mobileViewBox: readonly [number, number, number, number] = [1040, 120, 520, 420],
): SculptPreviewPath[] | null {
  const rt = wasmRuntime
  if (!rt) return null
  const inLen = encodeSculptToWasm(rt, cfg, tone, intensity, tolerance, mobileViewBox)
  if (inLen < 0) return null
  const status = rt.exports.bk_sculpt_commit_base(inLen)
  if (status !== 0) return null
  const meta = new DataView(rt.exports.memory.buffer, rt.metaPtr, 40)
  const byteLen = meta.getUint32(4, true)
  return decodeBsp1ToSvgPaths(rt, byteLen)
}

/** Applies a single active draft op (+ mirror) to Wasm's cached base mesh in Linear Memory (< 0.3 ms). */
export function sculptPreviewDraftWasm(draft: SculptOp | null): SculptPreviewPath[] | null {
  const rt = wasmRuntime
  if (!rt) return null
  let inLen = 0
  if (draft) {
    const view = new DataView(rt.exports.memory.buffer, rt.inPtr, rt.inCap)
    inLen = writeSculptOp(view, 0, draft)
  }
  const status = rt.exports.bk_sculpt_preview_draft(inLen)
  if (status !== 0) return null
  const meta = new DataView(rt.exports.memory.buffer, rt.metaPtr, 40)
  const byteLen = meta.getUint32(4, true)
  return decodeBsp1ToSvgPaths(rt, byteLen)
}

/**
 * Compiles either a Sculpt or Formula BackdropSource into a verified <= 5 KiB FBP1 v1 pack
 * using the unified freestanding C++23 Wasm32 kernel (bit-identical to native fsus.backdrop_kernel).
 * Returns null only if Wasm has not been initialized yet (callers fall back to TS compiler).
 */
export function compileBackdropWithWasm(rawSource: BackdropSource): BackdropCompileResult | null {
  const rt = wasmRuntime
  if (!rt) return null
  const startedAt = typeof performance !== 'undefined' ? performance.now() : Date.now()
  const source = normalizeBackdropSource(rawSource)
  if (!source) {
    return {
      ok: false,
      error: { code: 'INVALID_SOURCE', message: 'Backdrop source schema is invalid.' },
      elapsedMs: (typeof performance !== 'undefined' ? performance.now() : Date.now()) - startedAt,
    }
  }

  let status: number
  if (source.mode === 'sculpt' && source.sculpt) {
    const inLen = encodeSculptToWasm(rt, source.sculpt, source.tone, source.intensity, source.tolerance, source.mobileViewBox)
    if (inLen < 0) {
      return {
        ok: false,
        error: { code: 'BUDGET_EXCEEDED', message: 'Sculpt command exceeds input buffer limit.' },
        elapsedMs: (typeof performance !== 'undefined' ? performance.now() : Date.now()) - startedAt,
      }
    }
    status = rt.exports.bk_sculpt_bake_fbp1(inLen)
  } else {
    const inLen = encodeFormulaToWasm(rt, source)
    if (inLen < 0) {
      return {
        ok: false,
        error: { code: 'BUDGET_EXCEEDED', message: 'Formula source exceeds input buffer limit.' },
        elapsedMs: (typeof performance !== 'undefined' ? performance.now() : Date.now()) - startedAt,
      }
    }
    status = rt.exports.bk_formula_bake_fbp1(inLen)
  }

  const meta = new DataView(rt.exports.memory.buffer, rt.metaPtr, 40)
  const elapsedMs = (typeof performance !== 'undefined' ? performance.now() : Date.now()) - startedAt
  if (status === 0) {
    const byteLength = meta.getUint32(4, true)
    const pathCount = meta.getUint32(8, true)
    const subpathCount = meta.getUint32(12, true)
    const cubicCount = meta.getUint32(16, true)
    const sampleCount = meta.getUint32(20, true)
    const bakedPack = new Uint8Array(new ArrayBuffer(byteLength))
    bakedPack.set(new Uint8Array(rt.exports.memory.buffer, rt.outPtr, byteLength))
    return {
      ok: true,
      bakedPack,
      stats: {
        byteLength,
        maxBytes: WireLimits.ArticleBackdropPackBytes,
        pathCount,
        subpathCount,
        cubicCount,
        sampleCount,
        elapsedMs,
      },
    }
  }

  const code = STATUS_TO_CODE[status] ?? 'INVALID_SOURCE'
  const groupIdx = meta.getInt32(24, true)
  const segIdx = meta.getInt32(28, true)
  const fieldId = meta.getInt32(32, true)
  const column = meta.getInt32(36, true)
  return {
    ok: false,
    error: {
      code,
      message: `Backdrop compilation failed (${code}).`,
      ...(groupIdx >= 0 && source.groups[groupIdx] ? { groupId: source.groups[groupIdx].id } : {}),
      ...(segIdx >= 0 ? { segmentIndex: segIdx } : {}),
      ...(FIELD_TO_NAME[fieldId] ? { field: FIELD_TO_NAME[fieldId] } : {}),
      ...(column >= 0 ? { column } : {}),
    },
    elapsedMs,
  }
}
