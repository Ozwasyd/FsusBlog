import assert from 'node:assert/strict'
import crypto from 'node:crypto'
import fs from 'node:fs'
import path from 'node:path'
import { expect, test, type Page } from '@playwright/test'
import {
  decodeBackdropPack,
  renderBackdropSvgHtml,
} from '../../web/contracts/article-backdrop'
import { compileExpression, ExprError, type EvalEnv } from '../../web/src/authoring/backdrop/ast'
import { compileBackdropSource } from '../../web/src/authoring/backdrop/compiler'
import {
  applySculptOpToBeams,
  buildFoldOpFromDrag,
  buildSliceOpFromDrag,
  cloneSculptBeams,
  evaluateSculptBeams,
  sculptBeamsToSvgPaths,
  suggestSculptMobileViewBox,
} from '../../web/src/authoring/backdrop/sculpt'
import {
  createCleanSculptSource,
  createCleanStarterSource,
  normalizeBackdropSource,
  type BackdropSource,
} from '../../web/src/authoring/backdrop/types'
import {
  compileBackdropWithWasm,
  initBackdropWasm,
  sculptCommitBaseWasm,
  sculptPreviewDraftWasm,
} from '../../web/src/authoring/backdrop/wasmKernel'
import { BACKDROP_SAMPLE_ARTICLES } from './backdrop-samples'

const REPO_ROOT = path.resolve(__dirname, '../..')
const SCREENSHOT_DIR = path.join(REPO_ROOT, 'build', 'playwright-results', 'backdrop-visuals')

interface SampleMeta {
  readonly id: number
  readonly title: string
  readonly tone: 'neutral' | 'academic-blue'
  readonly mobileViewBox: string
  readonly byteLength: number
}

function defaultEnv(overrides: Partial<EvalEnv> = {}): EvalEnv {
  return {
    t: 0.5,
    s: 0.5,
    i: 1,
    n: 5,
    u: 0.25,
    v: -0.5,
    sx: () => 220,
    sy: t => 40 + 920 * t,
    tx: () => 0,
    ty: () => 1,
    nx: () => 1,
    ny: () => 0,
    ax: () => 220,
    ay: () => 500,
    ...overrides,
  }
}

function buildGoldenPackMatchingCpp(): Uint8Array {
  const bytes: number[] = []
  const u16 = (v: number) => bytes.push(v & 0xff, (v >> 8) & 0xff)
  const u32 = (v: number) => bytes.push(v & 0xff, (v >> 8) & 0xff, (v >> 16) & 0xff, (v >>> 24) & 0xff)
  u32(0x31504246) // "FBP1"
  bytes.push(1, 1, 204, 0) // v1, academic-blue, intensity=204 (0.8), flags=0
  u16(920); u16(40); u16(620); u16(420) // mobileViewBox
  u16(2) // pathCount = 2
  // Path 0: opacity 255, 2 subpaths
  bytes.push(255, 2)
  u16(1); u16(5461); u16(5461)
  u16(10922); u16(16384); u16(16384); u16(21845); u16(21845); u16(27306)
  u16(1); u16(32768); u16(32768)
  u16(40000); u16(40000); u16(50000); u16(50000); u16(60074); u16(60074)
  // Path 1: opacity 128, 1 subpath
  bytes.push(128, 1)
  u16(1); u16(0); u16(0)
  u16(16384); u16(16384); u16(49151); u16(49151); u16(65535); u16(65535)
  return Uint8Array.from(bytes)
}

async function virtualPasskey(page: Page, baseURL: string) {
  const context = page.context()
  await context.addCookies([{ name: 'fsus_locale', value: 'en', url: baseURL }])
  const authenticator = await context.newCDPSession(page)
  await authenticator.send('WebAuthn.enable')
  await authenticator.send('WebAuthn.addVirtualAuthenticator', {
    options: {
      protocol: 'ctap2',
      transport: 'internal',
      hasResidentKey: true,
      hasUserVerification: true,
      isUserVerified: true,
      automaticPresenceSimulation: true,
    },
  })
  return authenticator
}

test('AST parser enforces strict safety without eval/Function and reports exact errors', () => {
  // Static security audit: zero eval or Function constructor anywhere in backdrop authoring/decoder modules
  for (const rel of [
    'web/contracts/article-backdrop.ts',
    'web/src/authoring/backdrop/ast.ts',
    'web/src/authoring/backdrop/compiler.ts',
    'web/src/authoring/backdrop/sculpt.ts',
    'web/src/authoring/backdrop/wasmKernel.ts',
    'web/src/authoring/backdrop/backdrop.worker.ts',
  ]) {
    const raw = fs.readFileSync(path.join(REPO_ROOT, rel), 'utf8')
    const stripped = raw.replace(/\/\*[\s\S]*?\*\//g, '').replace(/\/\/.*$/gm, '')
    const codeNoMethod = stripped.replace(/\beval\s*\(\s*(?:env|rawT|t)\s*:/g, 'methodEval(')
    assert.equal(/(?<!\.)\beval\s*\(/.test(codeNoMethod), false, `${rel} must never call eval()`)
    assert.equal(/\bnew\s+Function\b/.test(stripped), false, `${rel} must never use new Function`)
  }

  const expectCode = (expr: string, expected: ExprError['code']) => {
    let caught: unknown
    try {
      const compiled = compileExpression(expr)
      compiled.evaluate(defaultEnv())
    } catch (err) {
      caught = err
    }
    assert.ok(caught instanceof ExprError, `Expected ExprError(${expected}) for "${expr}", got ${String(caught)}`)
    assert.equal(caught.code, expected, `Wrong error code for "${expr}": ${caught.code}`)
  }

  expectCode('1 + * 2', 'SYNTAX_ERROR')
  expectCode('sin(t', 'SYNTAX_ERROR')
  expectCode('window', 'UNKNOWN_IDENT')
  expectCode('globalThis', 'UNKNOWN_IDENT')
  expectCode('eval(1)', 'UNKNOWN_FUNC')
  expectCode('sin(1, 2)', 'BAD_ARITY')
  expectCode('clamp(1)', 'BAD_ARITY')
  expectCode('1 / 0', 'DIV_BY_ZERO')
  expectCode('1 / (t - t)', 'DIV_BY_ZERO')
  expectCode('sqrt(-1)', 'NON_FINITE_VALUE')
  expectCode('exp(1000)', 'NON_FINITE_VALUE')
  expectCode('('.repeat(40) + '1' + ')'.repeat(40), 'EXPR_TOO_COMPLEX')

  // Valid math, case-insensitive constants, ternary, and deterministic 2D noise
  const env = defaultEnv({ t: 0.25, s: 0.5, v: 0.5 })
  assert.ok(Math.abs(compileExpression('sin(pi / 2) + cos(tau)').evaluate(env) - 2) < 1e-9)
  assert.equal(compileExpression('t < 0.5 ? 10 : -10').evaluate(env), 10)
  const n1 = compileExpression('fbm2d(t * 3, v * 2, 3)').evaluate(env)
  const n2 = compileExpression('fbm2d(t * 3, v * 2, 3)').evaluate(env)
  assert.equal(n1, n2, 'fbm2d must be strictly deterministic')
  assert.ok(Number.isFinite(n1) && Math.abs(n1) <= 1.5)
})

test('Piecewise compiler enforces C^-1, C^0, C^2, empty-segment, budget, and timeout contracts', () => {
  // 1. C^-1 jump produces disjoint SVG M subpaths with zero bridge
  const jumpSrc = BACKDROP_SAMPLE_ARTICLES[0].source
  const jumpRes = compileBackdropSource(jumpSrc, { deadlineMs: 200 })
  assert.equal(jumpRes.ok, true)
  const jumpDec = decodeBackdropPack(jumpRes.bakedPack)
  assert.ok(jumpRes.stats.byteLength <= 5120)
  for (const p of jumpDec.paths) {
    const mCount = (p.d.match(/M/g) ?? []).length
    assert.ok(mCount >= 3, `Expected >=3 disjoint M subpaths per beam for C^-1 sample, got ${mCount}`)
  }

  // 2. C^0 sharp welds exact breakpoint coordinates even with large right-side constant offset
  const sharpSrc: BackdropSource = {
    ...createCleanStarterSource(),
    groups: [{
      id: 'g1',
      label: 'Sharp Weld',
      beamCount: 1,
      frame: 'screen',
      opacityExpr: '1',
      anchors: [{ x: 200, y: 0 }, { x: 200, y: 1000 }],
      boundaries: [{ t: 0.5, join: 'sharp', smoothDelta: 0.04 }],
      segments: [
        { empty: false, dx: '120 * s', dy: '0' },
        { empty: false, dx: '500 - 120 * s', dy: '0' },
      ],
    }],
  }
  const sharpRes = compileBackdropSource(sharpSrc, { deadlineMs: 200 })
  assert.equal(sharpRes.ok, true)
  const sharpDec = decodeBackdropPack(sharpRes.bakedPack)
  assert.equal(sharpDec.paths.length, 1)
  assert.equal((sharpDec.paths[0].d.match(/M/g) ?? []).length, 1, 'C^0 sharp must stay welded in one subpath')
  assert.ok(sharpDec.paths[0].d.includes('320 500'), `C^0 sharp must hit exact vertex (320, 500): ${sharpDec.paths[0].d}`)

  // 3. C^2 smooth quintic blend compiles continuously within budget
  const smoothRes = compileBackdropSource(BACKDROP_SAMPLE_ARTICLES[2].source, { deadlineMs: 200 })
  assert.equal(smoothRes.ok, true)
  assert.ok(smoothRes.stats.byteLength <= 5120)
  const smoothDec = decodeBackdropPack(smoothRes.bakedPack)
  assert.equal(smoothDec.tone, 'academic-blue')

  // 4. Empty-only geometry fails cleanly with EMPTY_GEOMETRY
  const emptySrc = createCleanStarterSource()
  emptySrc.groups[0].segments[0].empty = true
  const emptyRes = compileBackdropSource(emptySrc, { deadlineMs: 200 })
  assert.equal(emptyRes.ok, false)
  assert.equal(emptyRes.error.code, 'EMPTY_GEOMETRY')

  // 5. Cooperative deadline / timeout circuit breaker fires cleanly
  const timeoutRes = compileBackdropSource(BACKDROP_SAMPLE_ARTICLES[2].source, { deadlineMs: 0 })
  assert.equal(timeoutRes.ok, false)
  assert.equal(timeoutRes.error.code, 'TIMEOUT')

  // 6. C++ <-> TS golden FBP1 byte-for-byte SVG parity + <0.5ms decode benchmark
  const golden = buildGoldenPackMatchingCpp()
  const decodedGolden = decodeBackdropPack(golden)
  assert.equal(
    decodedGolden.paths[0].d,
    'M0 0 C160 200 320 300 480 400 M800 500 C1011.9 632.4 1304.9 815.5 1600 1000',
  )
  assert.equal(decodedGolden.paths[1].d, 'M-160 -100 C320 200 1280 800 1760 1100')
  assert.equal(decodedGolden.paths[1].strokeOpacity, '0.502')
  const html = renderBackdropSvgHtml(golden, false)
  assert.ok(html.includes('data-backdrop-tone="academic-blue"'))
  assert.ok(html.includes('--fsusblog-backdrop-intensity:0.8'))
  assert.ok(html.includes('data-mobile-viewbox="920 40 620 420"'))

  // Decode speed check (<0.5ms median across 200 decodes of the heaviest sample)
  const packs = BACKDROP_SAMPLE_ARTICLES.map(sample => {
    const r = compileBackdropSource(sample.source, { deadlineMs: 200 })
    assert.equal(r.ok, true)
    return r.bakedPack
  })
  // Warm up JIT
  for (let i = 0; i < 30; i++) for (const p of packs) decodeBackdropPack(p)
  const t0 = performance.now()
  const rounds = 200
  for (let i = 0; i < rounds; i++) {
    for (const p of packs) decodeBackdropPack(p)
  }
  const avgMs = (performance.now() - t0) / (rounds * packs.length)
  assert.ok(avgMs < 0.5, `Expected <0.5ms backdrop decode, measured ${avgMs.toFixed(4)}ms`)
})

test('Sculpt Studio engine enforces C^-1 slice, C^0 fold, C^2 brushes, void erase, symmetry, and 5KB pack budget', () => {
  // 1. Clean sculpt starter compiles cleanly across all 4 base skeletons
  for (const skeleton of ['dual-vertical', 'dual-arc', 'right-wing', 'diagonal-rain'] as const) {
    const src = createCleanSculptSource(skeleton)
    const res = compileBackdropSource(src, { deadlineMs: 200 })
    assert.equal(res.ok, true, `Skeleton ${skeleton} failed to compile`)
    assert.ok(res.stats.byteLength <= 5120)
    const dec = decodeBackdropPack(res.bakedPack)
    const expectedPaths = skeleton === 'right-wing' ? 9 : 18
    assert.equal(dec.paths.length, expectedPaths, `Unexpected path count for ${skeleton}`)
    for (const p of dec.paths) {
      const op = p.strokeOpacity ? Number.parseFloat(p.strokeOpacity) : 1
      assert.ok(op >= 0.2 && op <= 1, `Expected quantized strokeOpacity in [0.2, 1], got ${p.strokeOpacity}`)
    }
  }

  // 2. C^-1 Slice splits beams into disjoint M subpaths on both mirrored wings
  const sliceSrc = createCleanSculptSource('dual-vertical')
  const sliceOp = buildSliceOpFromDrag({ x: 40, y: 420 }, { x: 340, y: 460 }, 1.0, 140, true)
  assert.ok(sliceOp)
  sliceSrc.sculpt!.ops.push(sliceOp)
  const sliceRes = compileBackdropSource(sliceSrc, { deadlineMs: 200 })
  assert.equal(sliceRes.ok, true)
  const sliceDec = decodeBackdropPack(sliceRes.bakedPack)
  for (const p of sliceDec.paths) {
    const mCount = (p.d.match(/M/g) ?? []).length
    assert.equal(mCount, 2, `Mirrored C^-1 slice must split every beam into 2 disjoint M subpaths, got ${mCount}`)
  }

  // 3. C^0 Fold inserts exact corner vertices and keeps every beam welded in 1 subpath
  const foldSrc = createCleanSculptSource('dual-vertical')
  const foldOp = buildFoldOpFromDrag({ x: 40, y: 380 }, { x: 340, y: 480 }, 1.0, 140, true)
  assert.ok(foldOp)
  foldSrc.sculpt!.ops.push(foldOp)
  const foldBeams = evaluateSculptBeams(foldSrc.sculpt!)
  assert.ok(
    foldBeams.every(b => b.chains.length === 1 && b.chains[0].some(v => v.corner === true)),
    'Every mirrored beam crossed by fold crease must have an explicit C^0 corner vertex',
  )
  const foldRes = compileBackdropSource(foldSrc, { deadlineMs: 200 })
  assert.equal(foldRes.ok, true)
  const foldDec = decodeBackdropPack(foldRes.bakedPack)
  for (const p of foldDec.paths) {
    assert.equal((p.d.match(/M/g) ?? []).length, 1, 'C^0 fold must remain welded in 1 subpath')
  }

  // 4. Combined Push + Pinch + Ripple + Void + JSON normalize roundtrip compiles within 5KB budget
  const richSrc = createCleanSculptSource('dual-arc')
  richSrc.tone = 'academic-blue'
  richSrc.sculpt!.linesPerWing = 14
  richSrc.sculpt!.spacing = 'inner-dense'
  richSrc.sculpt!.fade = 'inner-fade'
  richSrc.sculpt!.ops.push(
    { kind: 'push', points: [{ x: 140, y: 200 }, { x: 220, y: 240 }, { x: 260, y: 300 }], radius: 140, strength: 0.9, mirror: true },
    { kind: 'pinch', points: [{ x: 185, y: 520 }], radius: 150, strength: 0.85, mirror: true },
    { kind: 'ripple', points: [{ x: 160, y: 660 }, { x: 210, y: 760 }], radius: 130, amplitude: 28, wavelength: 95, mirror: true },
    { kind: 'void', points: [{ x: 190, y: 860 }], radius: 70, mirror: true },
  )
  const roundtripped = normalizeBackdropSource(JSON.parse(JSON.stringify(richSrc)))
  assert.ok(roundtripped && roundtripped.mode === 'sculpt' && roundtripped.sculpt?.ops.length === 4)
  const richRes = compileBackdropSource(roundtripped, { deadlineMs: 200 })
  assert.equal(richRes.ok, true)
  assert.ok(richRes.stats.byteLength <= 5120, `Rich sculpt pack exceeded 5120 B: ${richRes.stats.byteLength}`)
  const richDec = decodeBackdropPack(richRes.bakedPack)
  assert.equal(richDec.tone, 'academic-blue')

  // 5. Erasing all geometry returns EMPTY_GEOMETRY cleanly
  const wipedSrc = createCleanSculptSource('right-wing')
  for (let y = 0; y <= 1000; y += 160) {
    wipedSrc.sculpt!.ops.push({ kind: 'void', points: [{ x: 1410, y }], radius: 240, mirror: false })
  }
  const wipedRes = compileBackdropSource(wipedSrc, { deadlineMs: 200 })
  assert.equal(wipedRes.ok, false)
  assert.equal(wipedRes.error.code, 'EMPTY_GEOMETRY')

  // 6. Heavy 40-beam × 19-op stress sculpture compiles cleanly within 5120 B via adaptive RDP + tolerance,
  //    incremental drag evaluation stays consistent, smooth Q paths emit cleanly, and Auto Frame tracks focal Y.
  const stressSrc = createCleanSculptSource('dual-arc')
  stressSrc.sculpt!.linesPerWing = 20
  for (let i = 0; i < 8; i++) {
    const pts = Array.from({ length: 16 }, (_, k) => ({ x: 95 + k * 10, y: 120 + i * 95 + Math.sin(k * 0.4) * 24 }))
    stressSrc.sculpt!.ops.push({ kind: 'push', points: pts, radius: 145, strength: 0.75, mirror: true })
  }
  for (let i = 0; i < 4; i++) {
    stressSrc.sculpt!.ops.push({ kind: 'pinch', points: [{ x: 180, y: 200 + i * 190 }], radius: 135, strength: i % 2 ? -0.6 : 0.7, mirror: true })
  }
  stressSrc.sculpt!.ops.push(buildFoldOpFromDrag({ x: 50, y: 310 }, { x: 340, y: 390 }, 0.85, 140, true)!)
  stressSrc.sculpt!.ops.push(buildSliceOpFromDrag({ x: 50, y: 630 }, { x: 340, y: 655 }, 0.85, 140, true)!)
  for (let i = 0; i < 3; i++) {
    stressSrc.sculpt!.ops.push({ kind: 'ripple', points: [{ x: 120, y: 420 + i * 120 }, { x: 240, y: 420 + i * 120 }], radius: 135, amplitude: 22, wavelength: 95, mirror: true })
  }
  for (let i = 0; i < 2; i++) {
    stressSrc.sculpt!.ops.push({ kind: 'void', points: [{ x: 140, y: 780 + i * 70 }, { x: 240, y: 780 + i * 70 }], radius: 52, mirror: true })
  }
  const stressRes = compileBackdropSource(stressSrc, { deadlineMs: 200 })
  assert.equal(stressRes.ok, true, 'Heavy 40-beam stress sculpture must stay within 5 KB FBP1 budget')
  assert.ok(stressRes.stats.byteLength <= 5120)
  const stressBase = evaluateSculptBeams(stressSrc.sculpt!)
  const incPreview = sculptBeamsToSvgPaths(
    applySculptOpToBeams(cloneSculptBeams(stressBase), { kind: 'push', points: [{ x: 140, y: 300 }, { x: 220, y: 340 }], radius: 130, strength: 0.7, mirror: true }),
  )
  assert.equal(incPreview.length, 40)
  assert.ok(incPreview[0].d.includes('Q'), 'Live drag preview must emit smooth quadratic Q curves')
  const autoBox = suggestSculptMobileViewBox(stressSrc.sculpt!)
  assert.equal(autoBox.length, 4)
  assert.ok(autoBox[2] === 520 && autoBox[3] === 420 && autoBox[1] >= 24 && autoBox[1] <= 556)
})

test('Unified freestanding C++23 Wasm32 backdrop kernel matches Sculpt, Formula, stress budget, and error contracts', async () => {
  const ready = await initBackdropWasm()
  assert.equal(ready, true, 'Freestanding backdrop-kernel.generated.ts Wasm must initialize cleanly')

  // 1. All 3 published formula samples bake cleanly via C++23 Wasm32 within 5KB budget
  for (const sample of BACKDROP_SAMPLE_ARTICLES) {
    const res = compileBackdropWithWasm(sample.source)
    assert.ok(res && res.ok, `Wasm32 formula compile failed for ${sample.slug}: ${res && !res.ok ? res.error.code : 'null'}`)
    assert.ok(res.stats.byteLength <= 5120)
    const dec = decodeBackdropPack(res.bakedPack)
    assert.equal(dec.tone, sample.source.tone)
    assert.ok(dec.paths.length >= 14)
  }

  // 2. C^0 sharp weld + AST safety error codes in Wasm32 kernel
  const expectWasmErr = (dx: string, expected: string) => {
    const src = createCleanStarterSource()
    src.groups[0].segments[0].dx = dx
    const r = compileBackdropWithWasm(src)
    assert.ok(r && !r.ok && r.error.code === expected, `Expected Wasm32 ${expected} for "${dx}", got ${r && !r.ok ? r.error.code : 'ok'}`)
  }
  expectWasmErr('sin(t +', 'SYNTAX_ERROR')
  expectWasmErr('window', 'UNKNOWN_IDENT')
  expectWasmErr('eval(1)', 'UNKNOWN_FUNC')
  expectWasmErr('sin(1, 2)', 'BAD_ARITY')
  expectWasmErr('1 / 0', 'DIV_BY_ZERO')
  expectWasmErr('sqrt(-1)', 'NON_FINITE_VALUE')
  expectWasmErr('exp(1000)', 'NON_FINITE_VALUE')

  // 3. Sculpt Studio incremental Wasm32 base-mesh + draft preview + 40-beam stress bake
  const stressSrc = createCleanSculptSource('dual-arc')
  stressSrc.sculpt!.linesPerWing = 20
  for (let i = 0; i < 8; i++) {
    const pts = Array.from({ length: 16 }, (_, k) => ({ x: 95 + k * 10, y: 120 + i * 95 + Math.sin(k * 0.4) * 24 }))
    stressSrc.sculpt!.ops.push({ kind: 'push', points: pts, radius: 145, strength: 0.75, mirror: true })
  }
  stressSrc.sculpt!.ops.push(buildFoldOpFromDrag({ x: 50, y: 310 }, { x: 340, y: 390 }, 0.85, 140, true)!)
  stressSrc.sculpt!.ops.push(buildSliceOpFromDrag({ x: 50, y: 630 }, { x: 340, y: 655 }, 0.85, 140, true)!)

  const basePaths = sculptCommitBaseWasm(stressSrc.sculpt!)
  assert.ok(basePaths && basePaths.length === 40, 'Wasm32 sculptCommitBaseWasm must emit 40 beams')
  const draftPaths = sculptPreviewDraftWasm({
    kind: 'push',
    points: [{ x: 120, y: 260 }, { x: 220, y: 330 }],
    radius: 140,
    strength: 0.8,
    mirror: true,
  })
  assert.ok(draftPaths && draftPaths.length === 40 && draftPaths[0].d.includes('Q'), 'Wasm32 incremental drag preview emits smooth Q curves')

  const wasmBake = compileBackdropWithWasm(stressSrc)
  assert.ok(wasmBake && wasmBake.ok, `Wasm32 40-beam stress bake failed: ${wasmBake && !wasmBake.ok ? wasmBake.error.code : 'null'}`)
  assert.ok(wasmBake.stats.byteLength <= 5120)
  const decoded = decodeBackdropPack(wasmBake.bakedPack)
  assert.equal(decoded.paths.length, 40)

  // 4. Bit-for-bit SHA-384 parity with Native C++23 fsus.backdrop_kernel (Sculpt + Formula)
  const richSculpt: BackdropSource = {
    schema_version: 1, mode: 'sculpt', tone: 'academic-blue', intensity: 0.92, tolerance: 0.65,
    mobileViewBox: [1040, 120, 520, 420], groups: [],
    sculpt: {
      skeleton: 'dual-vertical', linesPerWing: 9, wingWidth: 185, wingMargin: 95,
      spacing: 'inner-dense', fade: 'center-solid', mirrorDefault: true,
      ops: [
        { kind: 'push', points: [{ x: 128, y: 240 }, { x: 200, y: 280 }, { x: 272, y: 320 }], radius: 135, strength: 0.8, mirror: true },
        { kind: 'pinch', points: [{ x: 185, y: 410 }], radius: 130, strength: 0.7, mirror: true },
        { kind: 'fold', x1: 80, y1: 460, x2: 336, y2: 520, shiftX: 92, shiftY: 8, span: 168, reach: 162, mirror: true },
        { kind: 'slice', x1: 80, y1: 680, x2: 352, y2: 700, shiftX: 104, shiftY: 2, gap: 20, reach: 155, mirror: true },
        { kind: 'ripple', points: [{ x: 140, y: 760 }, { x: 240, y: 820 }], radius: 120, amplitude: 22, wavelength: 95, mirror: true },
        { kind: 'void', points: [{ x: 185, y: 900 }], radius: 55, mirror: true },
      ],
    },
  }
  const richRes = compileBackdropWithWasm(richSculpt)
  assert.ok(richRes && richRes.ok)
  assert.equal(
    crypto.createHash('sha384').update(richRes.bakedPack).digest('hex'),
    'c806136f5bea9163daf1f190da529ec3be101e2e412ae2fe46d5f51272a53689b1766a4d9127852b6a0c63ee73d9d403',
    'Wasm32 sculpt SHA-384 must match native C++23 bit-for-bit',
  )

  const smoothFormula: BackdropSource = {
    schema_version: 1, tone: 'academic-blue', intensity: 0.95, tolerance: 0.55,
    mobileViewBox: [1040, 180, 540, 430],
    groups: [{
      id: 'g1', label: 'Laminar', beamCount: 8, frame: 'spine',
      opacityExpr: '0.42 + 0.58 * pow(1 - abs(v), 1.25)',
      anchors: [{ x: 195, y: 40 }, { x: 155, y: 310 }, { x: 210, y: 610 }, { x: 175, y: 960 }],
      boundaries: [{ t: 0.42, join: 'smooth', smoothDelta: 0.08 }, { t: 0.76, join: 'jump', smoothDelta: 0.04 }],
      segments: [
        { empty: false, dx: 'v * (65 + 42 * s) + 24 * sin(s * pi * 3 + v * 1.4)', dy: '0' },
        { empty: false, dx: 'v * (107 - 30 * s) + 18 * fbm2d(t * 3, v * 1.5, 3)', dy: '0' },
        { empty: false, dx: '-40 + v * 72', dy: '0' },
      ],
    }],
  }
  const smoothRes = compileBackdropWithWasm(smoothFormula)
  assert.ok(smoothRes && smoothRes.ok)
  assert.equal(
    crypto.createHash('sha384').update(smoothRes.bakedPack).digest('hex'),
    '6c15a1669c55d2beac4e04642be01666444fb55bf841a99b00062cb4aa6ea5829eea13b81bdbf0e353b370263bf31a66',
    'Wasm32 formula SHA-384 must match native C++23 bit-for-bit',
  )
})

test('3 distinct published sample articles satisfy optical guardrails, SSR/SPA parity, mobile scroll, and print rules', async ({ page }, info) => {
  const rawSamples = process.env.FSUSBLOG_E2E_BACKDROP_SAMPLES_JSON
  if (!rawSamples) throw new Error('Use run_web_e2e.py to provision the 3 backdrop sample articles')
  const samples = JSON.parse(rawSamples) as Record<string, SampleMeta>
  const isMobile = info.project.name.startsWith('mobile-')
  const isDark = info.project.name.endsWith('-dark')
  const maxCeiling = isDark ? 0.101 : 0.121

  const crashes: Error[] = []
  page.on('pageerror', error => crashes.push(error))
  fs.mkdirSync(SCREENSHOT_DIR, { recursive: true })

  // 1. Home and Archive pages must never render article backdrop elements
  for (const listPath of ['/', '/archive']) {
    await page.goto(listPath)
    await expect(page.locator('[data-fsus-article-backdrop]')).toHaveCount(0)
  }

  // 2. Verify all 3 distinct samples on SSR direct load + SPA navigation
  for (const slug of ['jump-fault', 'sharp-fold', 'smooth-harmonic'] as const) {
    const sample = samples[slug]
    assert.ok(sample && sample.id > 0, `Missing provisioned sample ${slug}`)

    // Direct SSR load
    await page.goto(`/article/${sample.id}`)
    await expect(page.getByRole('heading', { level: 1, name: sample.title })).toBeVisible()
    const backdrop = page.locator('[data-fsus-article-backdrop]')
    await expect(backdrop).toHaveCount(1)
    await expect(backdrop).toHaveAttribute('data-backdrop-tone', sample.tone)

    const metrics = await page.evaluate(() => {
      const el = document.querySelector<HTMLElement>('[data-fsus-article-backdrop]')
      const svg = el?.querySelector<SVGSVGElement>('svg')
      const pathEl = svg?.querySelector<SVGPathElement>('path')
      if (!el || !svg || !pathEl) return null
      const cs = getComputedStyle(el)
      const pathCs = getComputedStyle(pathEl)
      const ancestorOverflows: string[] = []
      let cur = el.parentElement
      while (cur && cur !== document.documentElement) {
        const ov = getComputedStyle(cur).overflow
        const ovy = getComputedStyle(cur).overflowY
        if (ov === 'hidden' || ovy === 'hidden') ancestorOverflows.push(`${cur.tagName}.${cur.className}:${ov}/${ovy}`)
        cur = cur.parentElement
      }
      return {
        position: cs.position,
        pointerEvents: cs.pointerEvents,
        opacity: Number.parseFloat(cs.opacity),
        width: el.getBoundingClientRect().width,
        height: cs.height,
        overflow: cs.overflow,
        maskImage: cs.maskImage || cs.webkitMaskImage,
        viewBox: svg.getAttribute('viewBox'),
        vectorEffect: pathEl.getAttribute('vector-effect'),
        strokeWidth: pathCs.strokeWidth,
        pathCount: svg.querySelectorAll('path').length,
        overflowX: document.documentElement.scrollWidth > document.documentElement.clientWidth,
        ancestorOverflows,
      }
    })

    assert.ok(metrics, `Backdrop DOM missing on /article/${sample.id}`)
    expect(metrics.pointerEvents).toBe('none')
    expect(metrics.vectorEffect).toBe('non-scaling-stroke')
    expect(metrics.strokeWidth).toBe('1px')
    expect(metrics.pathCount).toBeGreaterThanOrEqual(14)
    expect(metrics.opacity).toBeGreaterThan(0.01)
    expect(metrics.opacity).toBeLessThanOrEqual(maxCeiling)
    expect(metrics.overflowX).toBe(false)

    if (isMobile) {
      expect(metrics.position).toBe('absolute')
      expect(metrics.width).toBeLessThanOrEqual(420.5)
      expect(metrics.height).toBe('320px')
      expect(metrics.overflow).toBe('hidden')
      expect(metrics.viewBox).toBe(sample.mobileViewBox)
      expect(metrics.ancestorOverflows).toEqual([])
      expect(metrics.maskImage).toContain('radial-gradient')

      // Capture top viewport screenshot before scroll
      await page.screenshot({
        path: path.join(SCREENSHOT_DIR, `${slug}-${info.project.name}.png`),
      })

      // Scroll down into body prose and verify backdrop scrolls out cleanly while sticky header holds
      await page.evaluate(() => window.scrollTo(0, 620))
      await page.waitForTimeout(80)
      const afterScroll = await page.evaluate(() => {
        const bd = document.querySelector<HTMLElement>('[data-fsus-article-backdrop]')
        const header = document.querySelector<HTMLElement>('header.public-initial-header, .fsus-site-header')
        return {
          backdropBottom: bd ? bd.getBoundingClientRect().bottom : 999,
          headerTop: header ? header.getBoundingClientRect().top : 999,
        }
      })
      expect(afterScroll.backdropBottom).toBeLessThanOrEqual(0)
      expect(Math.abs(afterScroll.headerTop)).toBeLessThanOrEqual(2)
      await page.evaluate(() => window.scrollTo(0, 0))
    } else {
      expect(metrics.position).toBe('fixed')
      expect(metrics.viewBox).toBe('0 0 1600 1000')
      expect(metrics.maskImage).toContain('linear-gradient')

      await page.screenshot({
        path: path.join(SCREENSHOT_DIR, `${slug}-${info.project.name}.png`),
      })
    }

    // Print media hides backdrop cleanly
    await page.emulateMedia({ media: 'print' })
    const printDisplay = await backdrop.evaluate(el => getComputedStyle(el).display)
    expect(printDisplay).toBe('none')
    await page.emulateMedia({ media: 'screen' })
  }

  // 3. Verify client-side SPA navigation from /archive -> Sample 3 renders identical backdrop
  const sample3 = samples['smooth-harmonic']
  await page.goto('/archive')
  await expect(page.locator('[data-fsus-article-backdrop]')).toHaveCount(0)
  await page.locator(`a[href="/article/${sample3.id}"]`).first().click()
  await expect(page).toHaveURL(new RegExp(`/article/${sample3.id}$`))
  await expect(page.locator('[data-fsus-article-backdrop]')).toHaveCount(1)
  await expect(page.locator('[data-fsus-article-backdrop]')).toHaveAttribute('data-backdrop-tone', 'academic-blue')

  expect(crashes).toEqual([])
})

test('Darkroom CMS workbench stays distraction-free in write mode, catches formula errors in Worker, and publishes backdrop', async ({ page, baseURL }, info) => {
  // Run full Darkroom authoring E2E on desktop-light & desktop-dark (desktop studio workbench)
  test.skip(info.project.name.startsWith('mobile-'), 'Darkroom workbench authoring flow runs on desktop studio viewports')

  const tickets = JSON.parse(process.env.FSUSBLOG_E2E_BACKDROP_ADMIN_TICKETS ?? '{}') as Record<string, string[]>
  const ticket = tickets[info.project.name]?.[info.retry]
  if (!ticket || !baseURL) throw new Error('Use run_web_e2e.py to provision backdrop admin tickets')

  await virtualPasskey(page, baseURL)
  const crashes: Error[] = []
  page.on('pageerror', error => crashes.push(error))
  fs.mkdirSync(SCREENSHOT_DIR, { recursive: true })

  // Sign in via virtual Passkey
  await page.goto('/login?redirect=%2Fadmin%2Farticles%2Fwrite')
  await page.getByRole('button', { name: 'Set up your first Passkey' }).click()
  await page.getByLabel('One-time setup ticket').fill(ticket)
  await page.getByRole('button', { name: 'Create Passkey', exact: true }).click()
  await expect(page.getByText('Passkey created. Log in with your Passkey.')).toBeVisible()
  await page.getByRole('button', { name: 'Log in with Passkey' }).click()
  await expect(page).toHaveURL(/\/admin\/articles\/write$/)

  // 1. Writing mode stays zero-clutter: no Darkroom or backdrop canvas rendered while writing
  await expect(page.locator('dialog.backdrop-darkroom-dialog')).toHaveCount(0)
  await expect(page.locator('[data-fsus-article-backdrop]')).toHaveCount(0)

  const title = `Darkroom E2E ${info.project.name}`
  await page.locator('#article-title').fill(title)
  await page.locator('#article-body').fill(
    '## Opening Section\n\nLive prose rendered inside the 760px darkroom preview column.\n\n## Second Section\n\nPiecewise transition alignment target paragraph.',
  )

  // 2. Open Darkroom workbench from topbar
  await page.locator('[data-testid="open-backdrop-darkroom-btn"]').click()
  await expect(page.locator('dialog.backdrop-darkroom-dialog[open]')).toBeVisible()
  await expect(page.locator('[data-testid="backdrop-desktop-preview"]')).toContainText(title)

  // 3. Enable backdrop (opens visual Sculpt Studio by default, zero formulas shown)
  await page.locator('[data-testid="backdrop-toggle-enabled"]').click()
  await expect(page.locator('[data-testid="backdrop-sculpt-toolbar"]')).toBeVisible()
  await expect(page.locator('[data-testid="backdrop-sculpt-panel"]')).toBeVisible()
  await expect(page.locator('[data-testid="backdrop-compile-stats"]')).toBeVisible()
  await expect(page.locator('[data-testid="backdrop-save-btn"]')).toBeEnabled()

  // 3b. Sculpt directly on canvas with Push, Fold (C^0), and Slice (C^-1), then verify Undo/Redo & Ink Boost
  const sculptCanvas = page.locator('[data-testid="backdrop-sculpt-canvas"]')
  const box = await sculptCanvas.boundingBox()
  assert.ok(box && box.width > 100 && box.height > 100, 'Sculpt canvas bounding box missing')
  const dragOnCanvas = async (x1Frac: number, y1Frac: number, x2Frac: number, y2Frac: number) => {
    const sx = box.x + box.width * x1Frac
    const sy = box.y + box.height * y1Frac
    const ex = box.x + box.width * x2Frac
    const ey = box.y + box.height * y2Frac
    await page.mouse.move(sx, sy)
    await page.mouse.down()
    await page.mouse.move((sx + ex) / 2, (sy + ey) / 2, { steps: 4 })
    await page.mouse.move(ex, ey, { steps: 4 })
    await page.mouse.up()
  }

  // Push stroke on left wing (mirrored automatically to right wing)
  await dragOnCanvas(0.08, 0.24, 0.17, 0.32)
  await expect(page.locator('[data-testid="backdrop-sculpt-stroke-count"]')).toContainText('1')

  // Fold crease (C^0)
  await page.locator('[data-testid="backdrop-tool-fold"]').click()
  await expect(page.locator('[data-testid="backdrop-tool-fold"]')).toHaveAttribute('aria-pressed', 'true')
  await dragOnCanvas(0.05, 0.45, 0.21, 0.52)
  await expect(page.locator('[data-testid="backdrop-sculpt-stroke-count"]')).toContainText('2')

  // Slice fault (C^-1)
  await page.locator('[data-testid="backdrop-tool-slice"]').click()
  await expect(page.locator('[data-testid="backdrop-tool-slice"]')).toHaveAttribute('aria-pressed', 'true')
  await dragOnCanvas(0.05, 0.68, 0.22, 0.70)
  await expect(page.locator('[data-testid="backdrop-sculpt-stroke-count"]')).toContainText('3')
  await expect(page.locator('[data-testid="backdrop-compile-stats"]')).toBeVisible()

  // Undo & Redo via toolbar
  await page.locator('[data-testid="backdrop-sculpt-undo"]').click()
  await expect(page.locator('[data-testid="backdrop-sculpt-stroke-count"]')).toContainText('2')
  await page.locator('[data-testid="backdrop-sculpt-redo"]').click()
  await expect(page.locator('[data-testid="backdrop-sculpt-stroke-count"]')).toContainText('3')

  // Boost Ink defaults ON in Sculpt Studio for clear canvas visibility; capture studio screenshot, then test toggle
  await expect(page.locator('[data-testid="backdrop-desktop-preview"]')).toHaveAttribute('data-ink-boost', '1')
  await page.screenshot({
    path: path.join(SCREENSHOT_DIR, `darkroom-sculpt-desktop-${info.project.name}.png`),
  })
  await page.locator('[data-testid="backdrop-ink-boost"]').click()
  await expect(page.locator('[data-testid="backdrop-desktop-preview"]')).toHaveAttribute('data-ink-boost', '0')
  await page.locator('[data-testid="backdrop-ink-boost"]').click()
  await expect(page.locator('[data-testid="backdrop-desktop-preview"]')).toHaveAttribute('data-ink-boost', '1')

  // Verify Auto Frame in Mobile preview tracks the sculpted region cleanly, then return to Desktop
  await page.locator('[data-testid="backdrop-device-toggle"]').getByText('Mobile', { exact: true }).click()
  await expect(page.locator('[data-testid="backdrop-mobile-auto-frame"]')).toBeVisible()
  await page.locator('[data-testid="backdrop-mobile-auto-frame"]').click()
  await expect(page.locator('[data-testid="backdrop-compile-stats"]')).toBeVisible()
  await page.locator('[data-testid="backdrop-device-toggle"]').getByText('Desktop', { exact: true }).click()

  // 4. Switch to Formula mode & verify live Worker error-handling keeps UI responsive & disables Save
  await page.locator('[data-testid="backdrop-mode-toggle"]').getByText('Formula', { exact: true }).click()
  const dxInput = page.locator('[data-testid="backdrop-dx-input"]')
  await dxInput.fill('sin(t +')
  await expect(page.locator('[data-testid="backdrop-compile-error"]')).toContainText('SYNTAX_ERROR')
  await expect(page.locator('[data-testid="backdrop-save-btn"]')).toBeDisabled()

  await dxInput.fill('1 / 0')
  await expect(page.locator('[data-testid="backdrop-compile-error"]')).toContainText('DIV_BY_ZERO')

  await dxInput.fill('sqrt(-1)')
  await expect(page.locator('[data-testid="backdrop-compile-error"]')).toContainText('NON_FINITE_VALUE')

  await dxInput.fill('v * 80')
  await expect(page.locator('[data-testid="backdrop-compile-stats"]')).toBeVisible()

  await page.locator('[data-testid="backdrop-segment-empty"]').check()
  await expect(page.locator('[data-testid="backdrop-compile-error"]')).toContainText('EMPTY_GEOMETRY')
  await page.locator('[data-testid="backdrop-segment-empty"]').uncheck()
  await expect(page.locator('[data-testid="backdrop-compile-stats"]')).toBeVisible()

  // 5. Split segment & import rich C^2 JSON source, test Light/Dark + Desktop/Mobile toggles
  await page.locator('[data-testid="backdrop-json-toggle"]').click()
  await page.locator('[data-testid="backdrop-json-textarea"]').fill(JSON.stringify(BACKDROP_SAMPLE_ARTICLES[2].source, null, 2))
  await page.locator('[data-testid="backdrop-json-apply"]').click()
  await expect(page.locator('[data-testid="backdrop-compile-stats"]')).toBeVisible()
  await page.locator('[data-testid="backdrop-json-toggle"]').click()

  // Capture desktop Darkroom screenshot
  await page.screenshot({
    path: path.join(SCREENSHOT_DIR, `darkroom-desktop-${info.project.name}.png`),
  })

  // Switch to Mobile preview inside Darkroom and verify cropper + phone preview render
  await page.locator('[data-testid="backdrop-device-toggle"]').getByText('Mobile', { exact: true }).click()
  await expect(page.locator('[data-testid="backdrop-mobile-cropper"]')).toBeVisible()
  await expect(page.locator('[data-testid="backdrop-mobile-preview"]')).toBeVisible()
  await page.screenshot({
    path: path.join(SCREENSHOT_DIR, `darkroom-mobile-${info.project.name}.png`),
  })

  // 6. Save & Publish directly from Darkroom (auto-saves new draft, attaches backdrop, publishes)
  const backdropSaveResp = page.waitForResponse(r => new URL(r.url()).pathname === '/api/v2/authoring/draft/backdrop.aeds')
  const publishResp = page.waitForResponse(r => new URL(r.url()).pathname === '/api/v2/authoring/publish.aeds')
  await page.locator('[data-testid="backdrop-save-publish-btn"]').click()
  expect((await backdropSaveResp).status()).toBe(200)
  expect((await publishResp).status()).toBe(200)
  await expect(page.locator('dialog.backdrop-darkroom-dialog[open]')).toHaveCount(0)

  // Verify the newly published article renders its Academic Blue backdrop publicly
  const match = page.url().match(/\/admin\/articles\/edit\/(\d+)/)
  assert.ok(match, `Expected editor URL with saved article id, got ${page.url()}`)
  await page.goto(`/article/${match[1]}`)
  await expect(page.locator('[data-fsus-article-backdrop]')).toHaveCount(1)
  await expect(page.locator('[data-fsus-article-backdrop]')).toHaveAttribute('data-backdrop-tone', 'academic-blue')

  expect(crashes).toEqual([])
})
