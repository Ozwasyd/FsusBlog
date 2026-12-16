<script setup lang="ts">
import { computed, markRaw, nextTick, onBeforeUnmount, onMounted, ref, shallowRef, watch } from 'vue'
import { FsusAlert, FsusButton, FsusSegmentedControl, FsusTag, type FsusSegmentOption } from '@ozwasyd/fsusui'
import '@ozwasyd/fsusui/styles/markdown.css'
import { FsusMarkdownRenderer } from '@ozwasyd/fsusui/markdown'
import { decodeBackdropPack, type DecodedBackdropPack } from '../../contracts/article-backdrop'
import { draftBackdrop } from '../../contracts/article-backdrop-client'
import { articleMedia } from '../../contracts/article-media'
import { ApiError } from '../../contracts/client'
import { privateMediaHref } from '../../contracts/private-media'
import { WireLimits } from '../../contracts/wire-constants.generated'
import ArticleBackdrop from '../components/ArticleBackdrop.vue'
import ArticleMarkdownScope from '../components/ArticleMarkdownScope.vue'
import { siteTitle } from '../siteBrand'
import { t } from '../siteLocale'
import { buildGuideSpine } from './backdrop/compiler'
import {
  applySculptOpToBeams,
  buildFoldOpFromDrag,
  buildSliceOpFromDrag,
  cloneSculptBeams,
  evaluateSculptBeams,
  sculptBeamsToSvgPaths,
  simplifyStrokePoints,
  suggestSculptMobileViewBox,
  type SculptBeam,
  type SculptPreviewPath,
} from './backdrop/sculpt'
import {
  initBackdropWasm,
  isBackdropWasmReady,
  sculptCommitBaseWasm,
  sculptPreviewDraftWasm,
} from './backdrop/wasmKernel'
import {
  BACKDROP_LOGICAL_HEIGHT,
  BACKDROP_LOGICAL_WIDTH,
  BACKDROP_MAX_ANCHORS,
  BACKDROP_MAX_BEAMS_PER_GROUP,
  BACKDROP_MAX_GROUPS,
  BACKDROP_MAX_SCULPT_OPS,
  BACKDROP_MAX_SEGMENTS,
  cloneBackdropSource,
  createCleanSculptSource,
  createCleanStarterGroup,
  createCleanStarterSource,
  createDefaultAnchors,
  createDefaultSculptConfig,
  normalizeBackdropSource,
  type AnchorPoint,
  type BackdropCompileError,
  type BackdropCompileStats,
  type BackdropEditorMode,
  type BackdropSource,
  type BeamGroup,
  type CoordFrame,
  type JoinMode,
  type SculptConfig,
  type SculptFade,
  type SculptOp,
  type SculptPoint,
  type SculptSkeleton,
  type SculptSpacing,
  type SculptTool,
} from './backdrop/types'
import { BACKDROP_WORKER_TIMEOUT_MS, BackdropCompilerClient } from './backdrop/workerClient'
import type { BackdropEdit } from './writeCommandAdapter'

const props = defineProps<{
  open: boolean
  articleId: number
  revision: bigint
  credential?: string
  draftTitle: string
  draftBody: string
  coverMediaId?: string | null
  canChange: boolean
  canPublish: boolean
  saveBackdrop: (backdrop: BackdropEdit, options?: Readonly<{ publish?: boolean }>) => Promise<boolean>
}>()

const emit = defineEmits<{
  close: []
  saved: []
  published: []
}>()

const nativeMarkdown = import.meta.env.FSUS_MARKDOWN_NATIVE

const dialogEl = ref<HTMLDialogElement>()
const desktopHostEl = ref<HTMLElement>()
const overlaySvgEl = ref<SVGSVGElement>()
const sculptOverlaySvgEl = ref<SVGSVGElement>()
const sculptLiveSvgEl = ref<SVGSVGElement>()
const reticleEl = ref<SVGCircleElement>()
const reticleMirrorEl = ref<SVGCircleElement>()
const sculptToolbarEl = ref<HTMLElement>()
const cropSvgEl = ref<SVGSVGElement>()
const rulerTrackEl = ref<HTMLElement>()

const previewTheme = ref<'light' | 'dark'>('light')
const previewDevice = ref<'desktop' | 'mobile'>('desktop')
const showGuides = ref(true)
const inkBoost = ref(true)
const showJsonPanel = ref(false)
const freehandMode = ref(false)
const freehandStroke = shallowRef<AnchorPoint[]>([])

const activeTool = ref<SculptTool>('push')
const brushRadius = ref(135)
const brushStrength = ref(0.8)
const pinchDirection = ref<'in' | 'out'>('in')
const rippleAmplitude = ref(24)
const rippleWavelength = ref(110)
const sculptGesture = shallowRef<{
  tool: SculptTool
  rawPoints: SculptPoint[]
  altKey: boolean
} | null>(null)
const sculptDraftOp = shallowRef<SculptOp | null>(null)
const sculptLivePaths = shallowRef<readonly SculptPreviewPath[] | null>(null)
const sculptUndoStack = shallowRef<SculptOp[][]>([])
const sculptRedoStack = shallowRef<SculptOp[][]>([])
const toolbarStatusMsg = ref('')

// Non-reactive hot-path scratch state (avoids Vue VDOM re-renders during 120Hz hover/drag)
let sculptHoverCoord: SculptPoint | null = null
let sculptDragBaseBeams: SculptBeam[] | null = null
let sculptWasmBaseActive = false
let sculptRafId = 0
let sculptLiveDirty = false
let cachedRects = new WeakMap<Element, DOMRect>()

function invalidateCachedRects() {
  cachedRects = new WeakMap<Element, DOMRect>()
}

function getElementRect(el: Element, forceRefresh = false): DOMRect {
  if (!forceRefresh) {
    const cached = cachedRects.get(el)
    if (cached && cached.width > 0 && cached.height > 0) return cached
  }
  const rect = el.getBoundingClientRect()
  if (rect.width > 0 && rect.height > 0) cachedRects.set(el, rect)
  return rect
}

function markSculptOpsRaw(src: BackdropSource): BackdropSource {
  if (src.sculpt && src.sculpt.ops.length > 0) {
    src.sculpt.ops = src.sculpt.ops.map(op => markRaw(op))
  }
  return src
}

const loading = ref(false)
const saving = ref(false)
const loadError = ref('')
const saveError = ref('')
const confirmDiscard = ref(false)
const dirty = ref(false)

const enabled = ref(false)
const source = ref<BackdropSource>(createCleanSculptSource())
const activeGroupIdx = ref(0)
const selectedSegmentIdx = ref(0)
const selectedBoundaryIdx = ref(0)

const compiledPack = shallowRef<Uint8Array | null>(null)
const compiledDecoded = shallowRef<DecodedBackdropPack | null>(null)
const compileStats = shallowRef<BackdropCompileStats | null>(null)
const compileError = shallowRef<BackdropCompileError | null>(null)
const compiling = ref(false)
const loadedCoverMediaId = ref<string | null>(null)

const jsonDraft = ref('')
const jsonError = ref('')
const jsonCopied = ref(false)

const desktopScale = ref(0.55)
const draggingBoundaryIdx = ref<number | null>(null)
const draggingAnchorIdx = ref<number | null>(null)
const cropDrag = ref<{
  mode: 'move' | 'nw' | 'ne' | 'sw' | 'se'
  startX: number
  startY: number
  initial: [number, number, number, number]
} | null>(null)

let compiler: BackdropCompilerClient | null = null
let loadAbort = new AbortController()
let compileTimer: ReturnType<typeof setTimeout> | undefined
let compileSeq = 0
let resizeObserver: ResizeObserver | null = null

const themeOptions = computed<FsusSegmentOption[]>(() => [
  { label: t('author.articleBackdrop.themeLight'), value: 'light' },
  { label: t('author.articleBackdrop.themeDark'), value: 'dark' },
])

const modeOptions = computed<FsusSegmentOption[]>(() => [
  { label: t('author.articleBackdrop.modeSculpt'), value: 'sculpt' },
  { label: t('author.articleBackdrop.modeFormula'), value: 'formula' },
])

const pinchDirOptions = computed<FsusSegmentOption[]>(() => [
  { label: t('author.articleBackdrop.pinchIn'), value: 'in' },
  { label: t('author.articleBackdrop.pinchOut'), value: 'out' },
])

const editorMode = computed<BackdropEditorMode>(() =>
  source.value.mode === 'sculpt' ? 'sculpt' : 'formula',
)

const sculptConfig = computed<SculptConfig>(() => {
  if (!source.value.sculpt) {
    source.value.sculpt = createDefaultSculptConfig()
  }
  return source.value.sculpt
})

const sculptTools = computed<ReadonlyArray<{ id: SculptTool; label: string; hint: string; key: string }>>(() => [
  { id: 'push', label: t('author.articleBackdrop.toolPush'), hint: t('author.articleBackdrop.toolPushHint'), key: '1' },
  { id: 'pinch', label: t('author.articleBackdrop.toolPinch'), hint: t('author.articleBackdrop.toolPinchHint'), key: '2' },
  { id: 'fold', label: t('author.articleBackdrop.toolFold'), hint: t('author.articleBackdrop.toolFoldHint'), key: '3' },
  { id: 'slice', label: t('author.articleBackdrop.toolSlice'), hint: t('author.articleBackdrop.toolSliceHint'), key: '4' },
  { id: 'ripple', label: t('author.articleBackdrop.toolRipple'), hint: t('author.articleBackdrop.toolRippleHint'), key: '5' },
  { id: 'void', label: t('author.articleBackdrop.toolVoid'), hint: t('author.articleBackdrop.toolVoidHint'), key: '6' },
])

const activeToolInfo = computed(() =>
  sculptTools.value.find(item => item.id === activeTool.value) ?? sculptTools.value[0],
)

const skeletonOptions = computed<ReadonlyArray<{ id: SculptSkeleton; label: string }>>(() => [
  { id: 'dual-vertical', label: t('author.articleBackdrop.skeletonDualVertical') },
  { id: 'dual-arc', label: t('author.articleBackdrop.skeletonDualArc') },
  { id: 'right-wing', label: t('author.articleBackdrop.skeletonRightWing') },
  { id: 'diagonal-rain', label: t('author.articleBackdrop.skeletonDiagonalRain') },
])

const spacingOptions = computed<ReadonlyArray<{ id: SculptSpacing; label: string }>>(() => [
  { id: 'even', label: t('author.articleBackdrop.spacingEven') },
  { id: 'inner-dense', label: t('author.articleBackdrop.spacingInner') },
  { id: 'outer-dense', label: t('author.articleBackdrop.spacingOuter') },
  { id: 'center-dense', label: t('author.articleBackdrop.spacingCenter') },
])

const fadeOptions = computed<ReadonlyArray<{ id: SculptFade; label: string }>>(() => [
  { id: 'center-solid', label: t('author.articleBackdrop.fadeCenter') },
  { id: 'inner-fade', label: t('author.articleBackdrop.fadeInner') },
  { id: 'outer-fade', label: t('author.articleBackdrop.fadeOuter') },
  { id: 'uniform', label: t('author.articleBackdrop.fadeUniform') },
])

const canUndoSculpt = computed(() => sculptUndoStack.value.length > 0)
const canRedoSculpt = computed(() => sculptRedoStack.value.length > 0)
const sculptIsLineTool = computed(() => activeTool.value === 'fold' || activeTool.value === 'slice')
const sculptStrokeCount = computed(() => sculptConfig.value.ops.length)

const sculptActiveLinePreview = computed(() => {
  const op = sculptDraftOp.value
  if (!op || (op.kind !== 'fold' && op.kind !== 'slice')) return null
  const mx = (op.x1 + op.x2) * 0.5
  const my = (op.y1 + op.y2) * 0.5
  return {
    x1: op.x1,
    y1: op.y1,
    x2: op.x2,
    y2: op.y2,
    mx,
    my,
    ax: mx + op.shiftX * 0.7,
    ay: my + op.shiftY * 0.7 + (op.kind === 'slice' ? op.gap : 26),
    mirror: op.mirror,
  }
})

const deviceOptions = computed<FsusSegmentOption[]>(() => [
  { label: t('author.articleBackdrop.deviceDesktop'), value: 'desktop' },
  { label: t('author.articleBackdrop.deviceMobile'), value: 'mobile' },
])

const toneOptions = computed<FsusSegmentOption[]>(() => [
  { label: t('author.articleBackdrop.toneNeutral'), value: 'neutral' },
  { label: t('author.articleBackdrop.toneBlue'), value: 'academic-blue' },
])

const frameOptions = computed<FsusSegmentOption[]>(() => [
  { label: t('author.articleBackdrop.frameScreen'), value: 'screen' },
  { label: t('author.articleBackdrop.frameSpine'), value: 'spine' },
])

const activeGroup = computed<BeamGroup>(() => {
  const idx = Math.max(0, Math.min(source.value.groups.length - 1, activeGroupIdx.value))
  return source.value.groups[idx]
})

const activeSegment = computed(() => {
  const g = activeGroup.value
  const idx = Math.max(0, Math.min(g.segments.length - 1, selectedSegmentIdx.value))
  return g.segments[idx]
})

const activeBoundary = computed(() => {
  const g = activeGroup.value
  if (g.boundaries.length === 0) return null
  const idx = Math.max(0, Math.min(g.boundaries.length - 1, selectedBoundaryIdx.value))
  return g.boundaries[idx]
})

const activeBoundaryAdjacentEmpty = computed(() => {
  const g = activeGroup.value
  if (g.boundaries.length === 0) return false
  const idx = Math.max(0, Math.min(g.boundaries.length - 1, selectedBoundaryIdx.value))
  return Boolean(g.segments[idx]?.empty || g.segments[idx + 1]?.empty)
})

const effectiveActiveBoundaryJoin = computed<JoinMode>(() => {
  if (!activeBoundary.value) return 'jump'
  return activeBoundaryAdjacentEmpty.value ? 'jump' : activeBoundary.value.join
})

const joinOptions = computed<FsusSegmentOption[]>(() => [
  { label: t('author.articleBackdrop.joinJump'), value: 'jump' },
  { label: t('author.articleBackdrop.joinSharp'), value: 'sharp', disabled: activeBoundaryAdjacentEmpty.value },
  { label: t('author.articleBackdrop.joinSmooth'), value: 'smooth', disabled: activeBoundaryAdjacentEmpty.value },
])

const segmentIntervals = computed(() => {
  const g = activeGroup.value
  const pts = [0, ...g.boundaries.map(b => b.t), 1]
  return g.segments.map((seg, i) => ({
    index: i,
    t0: pts[i],
    t1: pts[i + 1],
    empty: seg.empty,
  }))
})

const coverSrc = computed(() => {
  const mediaId = props.coverMediaId ?? loadedCoverMediaId.value
  return mediaId ? privateMediaHref(mediaId) : ''
})

const effectiveCeilingPct = computed(() => {
  const ceiling = previewTheme.value === 'dark' ? 0.10 : 0.12
  return (ceiling * source.value.intensity * 100).toFixed(2)
})

const byteMeterTone = computed<'neutral' | 'info' | 'warning' | 'danger' | 'success'>(() => {
  if (!enabled.value) return 'neutral'
  if (compileError.value) return 'danger'
  const len = compileStats.value?.byteLength ?? 0
  if (len > WireLimits.ArticleBackdropPackBytes) return 'danger'
  if (len > WireLimits.ArticleBackdropPackBytes * 0.85) return 'warning'
  return len > 0 ? 'success' : 'info'
})

const byteMeterText = computed(() => {
  if (!enabled.value) return t('author.articleBackdrop.statusEmpty')
  if (compileError.value) return compileError.value.code
  const bytes = compileStats.value?.byteLength ?? 0
  return `${(bytes / 1024).toFixed(2)} / ${(WireLimits.ArticleBackdropPackBytes / 1024).toFixed(1)} KB`
})

const canSave = computed(() => {
  if (!props.canChange || saving.value || loading.value || !dirty.value) return false
  if (!enabled.value) return true
  return Boolean(compiledPack.value && !compileError.value && !compiling.value)
})

const canSaveAndPublish = computed(() => {
  if (!props.canPublish || !props.canChange || saving.value || loading.value) return false
  if (!enabled.value) return true
  return Boolean(compiledPack.value && !compileError.value && !compiling.value)
})

const guideSpinePath = computed(() => {
  if (!enabled.value) return ''
  const spine = buildGuideSpine(activeGroup.value.anchors)
  const parts: string[] = []
  const steps = 64
  for (let i = 0; i <= steps; i++) {
    const p = spine.eval(i / steps)
    parts.push(`${i === 0 ? 'M' : 'L'}${p.x.toFixed(1)} ${p.y.toFixed(1)}`)
  }
  return parts.join(' ')
})

const freehandPolylinePoints = computed(() =>
  freehandStroke.value.map(p => `${p.x.toFixed(1)},${p.y.toFixed(1)}`).join(' '),
)

const activeAlignmentY = computed<number | null>(() => {
  if (draggingBoundaryIdx.value !== null) {
    const b = activeGroup.value.boundaries[draggingBoundaryIdx.value]
    return b ? b.t * BACKDROP_LOGICAL_HEIGHT : null
  }
  if (activeBoundary.value) return activeBoundary.value.t * BACKDROP_LOGICAL_HEIGHT
  return null
})

function detectCurrentDocumentTheme(): 'light' | 'dark' {
  const root = document.documentElement
  if (root.getAttribute('data-fsus-theme') === 'dark' || root.getAttribute('data-theme-resolved') === 'dark' || root.classList.contains('dark')) {
    return 'dark'
  }
  return 'light'
}

function clamp(v: number, lo: number, hi: number): number {
  return v < lo ? lo : v > hi ? hi : v
}

function updateDesktopScale() {
  invalidateCachedRects()
  const host = desktopHostEl.value
  if (!host) return
  const availW = Math.max(240, host.clientWidth - 88)
  const availH = Math.max(240, host.clientHeight - 32)
  const scale = Math.min(availW / BACKDROP_LOGICAL_WIDTH, availH / BACKDROP_LOGICAL_HEIGHT, 1)
  desktopScale.value = Math.max(0.28, scale)
}

function ensureCompiler(): BackdropCompilerClient {
  if (!compiler) compiler = new BackdropCompilerClient()
  return compiler
}

function scheduleCompile(immediate = false) {
  if (compileTimer !== undefined) {
    clearTimeout(compileTimer)
    compileTimer = undefined
  }
  if (!enabled.value) {
    compileSeq++
    compiling.value = false
    compiledPack.value = null
    compiledDecoded.value = null
    compileStats.value = null
    compileError.value = null
    return
  }

  const run = async () => {
    const seq = ++compileSeq
    compiling.value = true
    const snapshot = cloneBackdropSource(source.value)
    const result = await ensureCompiler().compile(snapshot, BACKDROP_WORKER_TIMEOUT_MS, { alreadyCloned: true })
    if (seq !== compileSeq) return
    compiling.value = false
    if (result.ok) {
      compiledPack.value = result.bakedPack
      compileStats.value = result.stats
      compileError.value = null
      sculptLivePaths.value = null
      try {
        compiledDecoded.value = decodeBackdropPack(result.bakedPack)
      } catch {
        compiledDecoded.value = null
      }
    } else {
      compiledPack.value = null
      compiledDecoded.value = null
      compileStats.value = null
      compileError.value = result.error
      sculptLivePaths.value = null
    }
  }

  if (immediate) {
    void run()
  } else {
    compileTimer = setTimeout(() => {
      compileTimer = undefined
      void run()
    }, 16)
  }
}

function markDirtyAndCompile(immediate = false) {
  dirty.value = true
  saveError.value = ''
  confirmDiscard.value = false
  if (showJsonPanel.value) syncJsonFromSource()
  scheduleCompile(immediate)
}

function syncJsonFromSource() {
  jsonDraft.value = JSON.stringify(source.value, null, 2)
  jsonError.value = ''
}

async function loadInitialBackdrop() {
  loadAbort.abort()
  const task = loadAbort = new AbortController()
  const signal = task.signal
  loadError.value = ''
  saveError.value = ''
  confirmDiscard.value = false
  dirty.value = false
  activeGroupIdx.value = 0
  selectedSegmentIdx.value = 0
  selectedBoundaryIdx.value = 0
  freehandMode.value = false
  freehandStroke.value = []
  sculptGesture.value = null
  sculptDraftOp.value = null
  sculptLivePaths.value = null
  sculptUndoStack.value = []
  sculptRedoStack.value = []
  sculptHoverCoord = null
  sculptDragBaseBeams = null
  syncSculptReticleDom()

  if (props.articleId <= 0 || !props.credential) {
    enabled.value = false
    loadedCoverMediaId.value = null
    source.value = createCleanSculptSource()
    scheduleCompile(true)
    return
  }

  loading.value = true
  try {
    const [state, mediaState] = await Promise.all([
      draftBackdrop(props.articleId, props.revision, props.credential, signal),
      articleMedia(props.articleId, props.revision, props.credential, signal).catch(() => null),
    ])
    if (signal.aborted) return
    loadedCoverMediaId.value = mediaState?.cover ?? null
    if (state.enabled && state.sourceJson.trim().length > 0) {
      const parsed = normalizeBackdropSource(JSON.parse(state.sourceJson))
      if (parsed) {
        source.value = markSculptOpsRaw(parsed)
        enabled.value = true
        if (state.bakedPack.byteLength > 0) {
          compiledPack.value = state.bakedPack
          try {
            compiledDecoded.value = decodeBackdropPack(state.bakedPack)
          } catch {
            compiledDecoded.value = null
          }
        }
        syncJsonFromSource()
        scheduleCompile(true)
        return
      }
    }
    enabled.value = false
    source.value = createCleanSculptSource()
    syncJsonFromSource()
    scheduleCompile(true)
  } catch (reason) {
    if (signal.aborted) return
    if (reason instanceof ApiError && reason.status === 404) {
      enabled.value = false
      source.value = createCleanSculptSource()
      scheduleCompile(true)
    } else {
      loadError.value = t('author.articleBackdrop.loadFailed')
    }
  } finally {
    if (loadAbort === task) loading.value = false
  }
}

function toggleEnabled() {
  if (enabled.value) {
    enabled.value = false
    freehandMode.value = false
    sculptGesture.value = null
    sculptDraftOp.value = null
    sculptLivePaths.value = null
    markDirtyAndCompile(true)
  } else {
    enabled.value = true
    if (source.value.mode !== 'sculpt' && source.value.groups.length === 0) {
      source.value = createCleanSculptSource()
    }
    markDirtyAndCompile(true)
  }
}

function setEditorMode(val: string | number) {
  const next: BackdropEditorMode = val === 'formula' ? 'formula' : 'sculpt'
  if (editorMode.value === next) return
  sculptGesture.value = null
  sculptDraftOp.value = null
  sculptLivePaths.value = null
  freehandMode.value = false
  freehandStroke.value = []
  source.value.mode = next
  if (next === 'sculpt' && !source.value.sculpt) {
    source.value.sculpt = createDefaultSculptConfig()
  }
  if (next === 'formula' && source.value.groups.length === 0) {
    source.value.groups = [createCleanStarterGroup(0)]
  }
  markDirtyAndCompile(true)
}

function selectSculptTool(tool: SculptTool) {
  activeTool.value = tool
  const info = sculptTools.value.find(item => item.id === tool)
  if (info) {
    toolbarStatusMsg.value = t('author.articleBackdrop.announcedTool', { tool: info.label })
  }
}

function ensureSculpt(): SculptConfig {
  if (!source.value.sculpt) source.value.sculpt = createDefaultSculptConfig()
  return source.value.sculpt
}

function pushSculptUndoSnapshot() {
  // Committed SculptOp instances are immutable markRaw objects; shallow-copying the ops list avoids deep Proxy/point clones.
  const ops = [...ensureSculpt().ops]
  const nextStack = [...sculptUndoStack.value, ops]
  if (nextStack.length > 50) nextStack.shift()
  sculptUndoStack.value = nextStack
  sculptRedoStack.value = []
}

function undoSculpt() {
  if (sculptUndoStack.value.length === 0) return
  const sc = ensureSculpt()
  const prev = sculptUndoStack.value[sculptUndoStack.value.length - 1]
  sculptUndoStack.value = sculptUndoStack.value.slice(0, -1)
  sculptRedoStack.value = [...sculptRedoStack.value, [...sc.ops]]
  sc.ops = [...prev]
  toolbarStatusMsg.value = t('author.articleBackdrop.announcedUndo')
  markDirtyAndCompile(true)
}

function redoSculpt() {
  if (sculptRedoStack.value.length === 0) return
  const sc = ensureSculpt()
  const next = sculptRedoStack.value[sculptRedoStack.value.length - 1]
  sculptRedoStack.value = sculptRedoStack.value.slice(0, -1)
  sculptUndoStack.value = [...sculptUndoStack.value, [...sc.ops]]
  sc.ops = [...next]
  toolbarStatusMsg.value = t('author.articleBackdrop.announcedRedo')
  markDirtyAndCompile(true)
}

function clearSculptStrokes() {
  const sc = ensureSculpt()
  if (sc.ops.length === 0) return
  pushSculptUndoSnapshot()
  sc.ops = []
  toolbarStatusMsg.value = t('author.articleBackdrop.announcedClear')
  markDirtyAndCompile(true)
}

function setSculptSkeleton(skeleton: SculptSkeleton) {
  const sc = ensureSculpt()
  sc.skeleton = skeleton
  if (skeleton === 'right-wing') {
    sc.mirrorDefault = false
  }
  markDirtyAndCompile(true)
}

function setSculptLines(e: Event) {
  const num = Math.round(Number((e.target as HTMLInputElement).value))
  if (!Number.isFinite(num)) return
  ensureSculpt().linesPerWing = clamp(num, 3, 24)
  markDirtyAndCompile()
}

function setSculptWingWidth(e: Event) {
  const num = Math.round(Number((e.target as HTMLInputElement).value))
  if (!Number.isFinite(num)) return
  ensureSculpt().wingWidth = clamp(num, 60, 320)
  markDirtyAndCompile()
}

function setSculptSpacing(spacing: SculptSpacing) {
  ensureSculpt().spacing = spacing
  markDirtyAndCompile(true)
}

function setSculptFade(fade: SculptFade) {
  ensureSculpt().fade = fade
  markDirtyAndCompile(true)
}

function setSculptMirror(e: Event) {
  ensureSculpt().mirrorDefault = (e.target as HTMLInputElement).checked
  dirty.value = true
}

function setBrushRadius(e: Event) {
  const num = Math.round(Number((e.target as HTMLInputElement).value))
  if (Number.isFinite(num)) brushRadius.value = clamp(num, 35, 320)
}

function setBrushStrength(e: Event) {
  const num = Number((e.target as HTMLInputElement).value)
  if (Number.isFinite(num)) brushStrength.value = clamp(Number(num.toFixed(2)), 0.2, 1.4)
}

function setRippleAmplitude(e: Event) {
  const num = Math.round(Number((e.target as HTMLInputElement).value))
  if (Number.isFinite(num)) rippleAmplitude.value = clamp(num, 6, 72)
}

function setRippleWavelength(e: Event) {
  const num = Math.round(Number((e.target as HTMLInputElement).value))
  if (Number.isFinite(num)) rippleWavelength.value = clamp(num, 40, 240)
}

function buildDraftOpFromGesture(
  tool: SculptTool,
  rawPoints: readonly SculptPoint[],
  altKey: boolean,
): SculptOp | null {
  if (rawPoints.length === 0) return null
  const mirror = ensureSculpt().mirrorDefault
  const radius = brushRadius.value
  const strength = brushStrength.value

  switch (tool) {
    case 'push': {
      const pts = simplifyStrokePoints(rawPoints, 12)
      if (pts.length < 2) return null
      return { kind: 'push', points: pts, radius, strength, mirror }
    }
    case 'pinch': {
      const pts = simplifyStrokePoints(rawPoints, 14)
      const sign = (pinchDirection.value === 'in' ? 1 : -1) * (altKey ? -1 : 1)
      return { kind: 'pinch', points: pts, radius, strength: Number((strength * sign).toFixed(2)), mirror }
    }
    case 'fold':
      if (rawPoints.length < 2) return null
      return buildFoldOpFromDrag(rawPoints[0], rawPoints[rawPoints.length - 1], strength, radius, mirror)
    case 'slice':
      if (rawPoints.length < 2) return null
      return buildSliceOpFromDrag(rawPoints[0], rawPoints[rawPoints.length - 1], strength, radius, mirror)
    case 'ripple': {
      const pts = simplifyStrokePoints(rawPoints, 14)
      return {
        kind: 'ripple',
        points: pts,
        radius,
        amplitude: rippleAmplitude.value,
        wavelength: rippleWavelength.value,
        mirror,
      }
    }
    case 'void': {
      const pts = simplifyStrokePoints(rawPoints, 12)
      return { kind: 'void', points: pts, radius: clamp(Math.round(radius * 0.65), 24, 220), mirror }
    }
  }
}

function effectiveReticleRadius(): number {
  return activeTool.value === 'void'
    ? clamp(Math.round(brushRadius.value * 0.65), 24, 220)
    : brushRadius.value
}

/** Updates SVG reticle directly without Vue template re-render (zero VDOM work at 120Hz). */
function syncSculptReticleDom() {
  const ring = reticleEl.value
  const mirrorRing = reticleMirrorEl.value
  if (!ring || !mirrorRing) return
  const pt = sculptHoverCoord
  if (!pt || sculptIsLineTool.value || !enabled.value || editorMode.value !== 'sculpt') {
    ring.style.display = 'none'
    mirrorRing.style.display = 'none'
    return
  }
  const r = String(effectiveReticleRadius())
  const cx = pt.x.toFixed(1)
  const cy = pt.y.toFixed(1)
  ring.style.display = ''
  ring.setAttribute('cx', cx)
  ring.setAttribute('cy', cy)
  ring.setAttribute('r', r)
  if (sculptConfig.value.mirrorDefault) {
    mirrorRing.style.display = ''
    mirrorRing.setAttribute('cx', (BACKDROP_LOGICAL_WIDTH - pt.x).toFixed(1))
    mirrorRing.setAttribute('cy', cy)
    mirrorRing.setAttribute('r', r)
  } else {
    mirrorRing.style.display = 'none'
  }
}

function applySculptLivePathsFast(paths: readonly SculptPreviewPath[]) {
  const svg = sculptLiveSvgEl.value
  if (svg && sculptLivePaths.value && svg.children.length === paths.length) {
    // Direct SVG DOM attribute update at 120Hz (zero Vue VDOM reconciliation).
    for (let i = 0; i < paths.length; i++) {
      const el = svg.children[i]
      const p = paths[i]
      el.setAttribute('d', p.d)
      el.setAttribute('stroke-opacity', String(p.strokeOpacity))
    }
    return
  }
  sculptLivePaths.value = paths
}

function flushSculptRafFrame() {
  sculptRafId = 0
  syncSculptReticleDom()
  if (!sculptLiveDirty) return
  sculptLiveDirty = false
  const g = sculptGesture.value
  if (!g) return
  const draft = buildDraftOpFromGesture(g.tool, g.rawPoints, g.altKey)
  sculptDraftOp.value = draft
  if (sculptWasmBaseActive) {
    const wasmPaths = sculptPreviewDraftWasm(draft)
    if (wasmPaths) {
      applySculptLivePathsFast(wasmPaths)
      return
    }
  }
  const base = sculptDragBaseBeams ?? evaluateSculptBeams(ensureSculpt())
  const beams = draft ? applySculptOpToBeams(cloneSculptBeams(base), draft) : base
  applySculptLivePathsFast(sculptBeamsToSvgPaths(beams))
}

function scheduleSculptFrame(dirtyLive: boolean) {
  if (dirtyLive) sculptLiveDirty = true
  if (sculptRafId !== 0) return
  if (typeof requestAnimationFrame === 'function') {
    sculptRafId = requestAnimationFrame(flushSculptRafFrame)
  } else {
    flushSculptRafFrame()
  }
}

function autoFrameMobileViewBox() {
  if (!enabled.value || editorMode.value !== 'sculpt') return
  source.value.mobileViewBox = suggestSculptMobileViewBox(ensureSculpt())
  markDirtyAndCompile(true)
}

function onSculptPointerDown(e: PointerEvent) {
  if (!enabled.value || editorMode.value !== 'sculpt' || e.button !== 0) return
  const pt = svgPointFromEvent(sculptOverlaySvgEl.value, e, true)
  if (!pt) return
  sculptHoverCoord = pt
  const sc = ensureSculpt()
  if (isBackdropWasmReady() && sculptCommitBaseWasm(sc, source.value.tone, source.value.intensity, source.value.tolerance, source.value.mobileViewBox)) {
    sculptWasmBaseActive = true
    sculptDragBaseBeams = null
  } else {
    sculptWasmBaseActive = false
    sculptDragBaseBeams = evaluateSculptBeams(sc)
  }
  sculptGesture.value = {
    tool: activeTool.value,
    rawPoints: [pt],
    altKey: e.altKey,
  }
  sculptOverlaySvgEl.value?.setPointerCapture(e.pointerId)
  sculptLiveDirty = true
  flushSculptRafFrame()
}

function onSculptPointerMove(e: PointerEvent) {
  const pt = svgPointFromEvent(sculptOverlaySvgEl.value, e)
  if (!pt) return
  sculptHoverCoord = pt
  const g = sculptGesture.value
  if (!g) {
    scheduleSculptFrame(false)
    return
  }
  if (g.tool === 'fold' || g.tool === 'slice') {
    g.rawPoints = [g.rawPoints[0], pt]
    scheduleSculptFrame(true)
    return
  }
  const last = g.rawPoints[g.rawPoints.length - 1]
  const dx = pt.x - last.x
  const dy = pt.y - last.y
  if (dx * dx + dy * dy >= 64) {
    g.rawPoints.push(pt)
    scheduleSculptFrame(true)
  } else {
    scheduleSculptFrame(false)
  }
}

function onSculptPointerUp() {
  if (sculptRafId !== 0 && typeof cancelAnimationFrame === 'function') {
    cancelAnimationFrame(sculptRafId)
    sculptRafId = 0
  }
  sculptLiveDirty = false
  const g = sculptGesture.value
  if (!g) return
  const finalized = buildDraftOpFromGesture(g.tool, g.rawPoints, g.altKey)
  sculptGesture.value = null
  sculptDraftOp.value = null
  sculptDragBaseBeams = null
  sculptWasmBaseActive = false
  if (finalized) {
    const sc = ensureSculpt()
    if (sc.ops.length < BACKDROP_MAX_SCULPT_OPS) {
      pushSculptUndoSnapshot()
      sc.ops = [...sc.ops, markRaw(finalized)]
      markDirtyAndCompile(true)
      return
    }
  }
  sculptLivePaths.value = null
}

function onSculptPointerLeave() {
  if (!sculptGesture.value) {
    sculptHoverCoord = null
    syncSculptReticleDom()
  }
}

function onSculptWheel(e: WheelEvent) {
  if (!enabled.value || editorMode.value !== 'sculpt') return
  e.preventDefault()
  const delta = e.deltaY > 0 ? -12 : 12
  brushRadius.value = clamp(brushRadius.value + delta, 35, 320)
  syncSculptReticleDom()
}

function onDialogKeydown(e: KeyboardEvent) {
  if (!props.open || !enabled.value || editorMode.value !== 'sculpt') return
  const target = e.target as HTMLElement | null
  if (target && (target.tagName === 'INPUT' || target.tagName === 'TEXTAREA' || target.tagName === 'SELECT')) {
    return
  }
  if ((e.metaKey || e.ctrlKey) && e.key.toLowerCase() === 'z') {
    e.preventDefault()
    if (e.shiftKey) redoSculpt()
    else undoSculpt()
    return
  }
  if ((e.metaKey || e.ctrlKey) && e.key.toLowerCase() === 'y') {
    e.preventDefault()
    redoSculpt()
    return
  }
  if (e.key === '[') {
    e.preventDefault()
    brushRadius.value = clamp(brushRadius.value - 16, 35, 320)
    return
  }
  if (e.key === ']') {
    e.preventDefault()
    brushRadius.value = clamp(brushRadius.value + 16, 35, 320)
    return
  }
  if (!e.metaKey && !e.ctrlKey && !e.altKey) {
    const match = sculptTools.value.find(item => item.key === e.key)
    if (match) {
      e.preventDefault()
      selectSculptTool(match.id)
    }
  }
}

// Progressive roving-tabindex fallback for vertical toolbar where native focusgroup is unsupported
let cleanupToolbarFallback: (() => void) | null = null

function bindToolbarKeyboardFallback(bar: HTMLElement | undefined) {
  cleanupToolbarFallback?.()
  cleanupToolbarFallback = null
  if (!bar || typeof HTMLElement === 'undefined' || 'focusGroup' in HTMLElement.prototype) return

  const getItems = () => Array.from(bar.querySelectorAll<HTMLButtonElement>('button'))
  const initItems = getItems()
  initItems.forEach((b, i) => { b.tabIndex = i === 0 ? 0 : -1 })

  const onFocusIn = (e: FocusEvent) => {
    const items = getItems()
    const target = e.target as HTMLButtonElement | null
    if (!target || !items.includes(target)) return
    items.forEach(b => { b.tabIndex = b === target ? 0 : -1 })
  }
  const onKeyDown = (e: KeyboardEvent) => {
    const items = getItems()
    if (items.length === 0) return
    const idx = items.indexOf(document.activeElement as HTMLButtonElement)
    if (idx === -1) return
    let next = -1
    if (e.key === 'ArrowDown') next = (idx + 1) % items.length
    else if (e.key === 'ArrowUp') next = (idx - 1 + items.length) % items.length
    else if (e.key === 'Home') next = 0
    else if (e.key === 'End') next = items.length - 1
    if (next === -1) return
    e.preventDefault()
    items.forEach((b, i) => { b.tabIndex = i === next ? 0 : -1 })
    items[next].focus()
  }
  bar.addEventListener('focusin', onFocusIn)
  bar.addEventListener('keydown', onKeyDown)
  cleanupToolbarFallback = () => {
    bar.removeEventListener('focusin', onFocusIn)
    bar.removeEventListener('keydown', onKeyDown)
  }
}

watch(sculptToolbarEl, el => {
  bindToolbarKeyboardFallback(el)
})

function setTone(val: string | number) {
  source.value.tone = val === 'academic-blue' ? 'academic-blue' : 'neutral'
  markDirtyAndCompile(true)
}

function setIntensity(e: Event) {
  const num = Number((e.target as HTMLInputElement).value)
  if (!Number.isFinite(num)) return
  source.value.intensity = clamp(Number(num.toFixed(2)), 0.3, 1)
  markDirtyAndCompile()
}

function setTolerance(e: Event) {
  const num = Number((e.target as HTMLInputElement).value)
  if (!Number.isFinite(num)) return
  source.value.tolerance = clamp(Number(num.toFixed(2)), 0.2, 4)
  markDirtyAndCompile()
}

function selectGroup(idx: number) {
  activeGroupIdx.value = clamp(idx, 0, source.value.groups.length - 1)
  selectedSegmentIdx.value = 0
  selectedBoundaryIdx.value = 0
  freehandMode.value = false
}

function addGroup() {
  if (source.value.groups.length >= BACKDROP_MAX_GROUPS) return
  const next = createCleanStarterGroup(source.value.groups.length)
  source.value.groups.push(next)
  activeGroupIdx.value = source.value.groups.length - 1
  selectedSegmentIdx.value = 0
  selectedBoundaryIdx.value = 0
  markDirtyAndCompile(true)
}

function removeActiveGroup() {
  if (source.value.groups.length <= 1) return
  source.value.groups.splice(activeGroupIdx.value, 1)
  activeGroupIdx.value = Math.max(0, activeGroupIdx.value - 1)
  selectedSegmentIdx.value = 0
  selectedBoundaryIdx.value = 0
  markDirtyAndCompile(true)
}

function setBeamCount(e: Event) {
  const num = Math.round(Number((e.target as HTMLInputElement).value))
  if (!Number.isFinite(num)) return
  activeGroup.value.beamCount = clamp(num, 1, BACKDROP_MAX_BEAMS_PER_GROUP)
  markDirtyAndCompile()
}

function setFrame(val: string | number) {
  activeGroup.value.frame = (val === 'spine' ? 'spine' : 'screen') as CoordFrame
  markDirtyAndCompile(true)
}

function setOpacityExpr(e: Event) {
  activeGroup.value.opacityExpr = (e.target as HTMLInputElement).value
  markDirtyAndCompile()
}

function setSegmentEmpty(e: Event) {
  const seg = activeSegment.value
  seg.empty = (e.target as HTMLInputElement).checked
  markDirtyAndCompile(true)
}

function setSegmentDx(e: Event) {
  activeSegment.value.dx = (e.target as HTMLInputElement).value
  markDirtyAndCompile()
}

function setSegmentDy(e: Event) {
  activeSegment.value.dy = (e.target as HTMLInputElement).value
  markDirtyAndCompile()
}

function setSegmentSamples(e: Event) {
  const raw = (e.target as HTMLInputElement).value.trim()
  if (!raw) {
    delete activeSegment.value.samples
  } else {
    const num = Math.round(Number(raw))
    if (Number.isFinite(num) && num >= 2) {
      activeSegment.value.samples = clamp(num, 2, 4096)
    }
  }
  markDirtyAndCompile()
}

function insertBreakpointAt(tVal: number) {
  const g = activeGroup.value
  if (g.segments.length >= BACKDROP_MAX_SEGMENTS) return
  const clamped = Number(clamp(tVal, 0.03, 0.97).toFixed(3))
  // Find which segment contains clamped
  let segIdx = g.boundaries.findIndex(b => clamped < b.t)
  if (segIdx === -1) segIdx = g.boundaries.length
  const leftT = segIdx === 0 ? 0 : g.boundaries[segIdx - 1].t
  const rightT = segIdx === g.boundaries.length ? 1 : g.boundaries[segIdx].t
  if (clamped - leftT < 0.015 || rightT - clamped < 0.015) return

  const curSeg = g.segments[segIdx]
  g.boundaries.splice(segIdx, 0, {
    t: clamped,
    join: curSeg.empty ? 'jump' : 'sharp',
    smoothDelta: 0.04,
  })
  g.segments.splice(segIdx + 1, 0, {
    empty: curSeg.empty,
    dx: curSeg.dx,
    dy: curSeg.dy,
    ...(curSeg.samples !== undefined ? { samples: curSeg.samples } : {}),
  })
  selectedBoundaryIdx.value = segIdx
  selectedSegmentIdx.value = segIdx + 1
  markDirtyAndCompile(true)
}

function splitSelectedSegment() {
  const interval = segmentIntervals.value[selectedSegmentIdx.value]
  if (!interval) return
  insertBreakpointAt((interval.t0 + interval.t1) / 2)
}

function removeSelectedBoundary() {
  const g = activeGroup.value
  if (g.boundaries.length === 0) return
  const idx = clamp(selectedBoundaryIdx.value, 0, g.boundaries.length - 1)
  g.boundaries.splice(idx, 1)
  g.segments.splice(idx + 1, 1)
  selectedBoundaryIdx.value = Math.max(0, idx - 1)
  selectedSegmentIdx.value = clamp(selectedSegmentIdx.value, 0, g.segments.length - 1)
  markDirtyAndCompile(true)
}

function moveBoundary(idx: number, rawT: number) {
  const g = activeGroup.value
  const b = g.boundaries[idx]
  if (!b) return
  const lo = idx === 0 ? 0.02 : g.boundaries[idx - 1].t + 0.015
  const hi = idx === g.boundaries.length - 1 ? 0.98 : g.boundaries[idx + 1].t - 0.015
  if (lo >= hi) return
  b.t = Number(clamp(rawT, lo, hi).toFixed(3))
  markDirtyAndCompile()
}

function setActiveBoundaryT(e: Event) {
  const num = Number((e.target as HTMLInputElement).value)
  if (!Number.isFinite(num)) return
  moveBoundary(selectedBoundaryIdx.value, num)
}

function setActiveBoundaryJoin(val: string | number) {
  const b = activeBoundary.value
  if (!b || activeBoundaryAdjacentEmpty.value) return
  b.join = (val === 'jump' || val === 'sharp' || val === 'smooth' ? val : 'sharp') as JoinMode
  markDirtyAndCompile(true)
}

function setActiveBoundaryDelta(e: Event) {
  const b = activeBoundary.value
  if (!b) return
  const num = Number((e.target as HTMLInputElement).value)
  if (!Number.isFinite(num)) return
  b.smoothDelta = clamp(Number(num.toFixed(3)), 0.005, 0.25)
  markDirtyAndCompile()
}

// Vertical ruler pointer interactions
function onRulerTrackClick(e: MouseEvent) {
  if (!enabled.value || !rulerTrackEl.value) return
  const rect = getElementRect(rulerTrackEl.value, true)
  if (rect.height <= 0) return
  const tVal = (e.clientY - rect.top) / rect.height
  insertBreakpointAt(tVal)
}

function startBoundaryDrag(idx: number, e: PointerEvent) {
  e.stopPropagation()
  selectedBoundaryIdx.value = idx
  draggingBoundaryIdx.value = idx
  if (rulerTrackEl.value) getElementRect(rulerTrackEl.value, true)
  ;(e.currentTarget as HTMLElement).setPointerCapture(e.pointerId)
}

function moveBoundaryDrag(idx: number, e: PointerEvent) {
  if (draggingBoundaryIdx.value !== idx || !rulerTrackEl.value) return
  const rect = getElementRect(rulerTrackEl.value)
  if (rect.height <= 0) return
  moveBoundary(idx, (e.clientY - rect.top) / rect.height)
}

function endBoundaryDrag(idx: number) {
  if (draggingBoundaryIdx.value === idx) draggingBoundaryIdx.value = null
}

function onBoundaryKeydown(idx: number, e: KeyboardEvent) {
  const step = e.shiftKey ? 0.005 : 0.015
  const b = activeGroup.value.boundaries[idx]
  if (!b) return
  if (e.key === 'ArrowUp') {
    e.preventDefault()
    moveBoundary(idx, b.t - step)
  } else if (e.key === 'ArrowDown') {
    e.preventDefault()
    moveBoundary(idx, b.t + step)
  } else if (e.key === 'Delete' || e.key === 'Backspace') {
    e.preventDefault()
    selectedBoundaryIdx.value = idx
    removeSelectedBoundary()
  }
}

// Logical SVG coordinate conversion
function svgPointFromEvent(svg: SVGSVGElement | undefined, e: PointerEvent | MouseEvent, forceRefresh = false): AnchorPoint | null {
  if (!svg) return null
  const rect = getElementRect(svg, forceRefresh)
  if (rect.width <= 0 || rect.height <= 0) return null
  return {
    x: ((e.clientX - rect.left) / rect.width) * BACKDROP_LOGICAL_WIDTH,
    y: ((e.clientY - rect.top) / rect.height) * BACKDROP_LOGICAL_HEIGHT,
  }
}

// Anchor dragging & freehand spine sketching
function startAnchorDrag(idx: number, e: PointerEvent) {
  if (freehandMode.value) return
  e.stopPropagation()
  draggingAnchorIdx.value = idx
  if (overlaySvgEl.value) getElementRect(overlaySvgEl.value, true)
  ;(e.currentTarget as Element).setPointerCapture(e.pointerId)
}

function moveAnchorDrag(idx: number, e: PointerEvent) {
  if (draggingAnchorIdx.value !== idx) return
  const pt = svgPointFromEvent(overlaySvgEl.value, e)
  if (!pt) return
  const anchor = activeGroup.value.anchors[idx]
  if (!anchor) return
  anchor.x = Math.round(clamp(pt.x, -160, 1760))
  anchor.y = Math.round(clamp(pt.y, -100, 1100))
  markDirtyAndCompile()
}

function endAnchorDrag(idx: number) {
  if (draggingAnchorIdx.value === idx) draggingAnchorIdx.value = null
}

function removeAnchor(idx: number) {
  const anchors = activeGroup.value.anchors
  if (anchors.length <= 2) return
  anchors.splice(idx, 1)
  markDirtyAndCompile(true)
}

function resetSpine() {
  const defaultX = activeGroupIdx.value % 2 === 0 ? 220 : 1380
  activeGroup.value.anchors = createDefaultAnchors(defaultX)
  freehandMode.value = false
  freehandStroke.value = []
  markDirtyAndCompile(true)
}

function resamplePolylineToAnchors(stroke: readonly AnchorPoint[], count = 8): AnchorPoint[] {
  if (stroke.length < 2) return createDefaultAnchors(220)
  const cum: number[] = [0]
  let total = 0
  for (let i = 1; i < stroke.length; i++) {
    total += Math.hypot(stroke[i].x - stroke[i - 1].x, stroke[i].y - stroke[i - 1].y)
    cum.push(total)
  }
  if (total < 12) return createDefaultAnchors(Math.round(clamp(stroke[0].x, 40, 1560)))
  const out: AnchorPoint[] = []
  const targetCount = clamp(count, 4, Math.min(10, BACKDROP_MAX_ANCHORS))
  for (let k = 0; k < targetCount; k++) {
    const targetDist = (k / (targetCount - 1)) * total
    let seg = 0
    while (seg < cum.length - 2 && cum[seg + 1] < targetDist) seg++
    const segLen = Math.max(1e-6, cum[seg + 1] - cum[seg])
    const r = clamp((targetDist - cum[seg]) / segLen, 0, 1)
    const x = stroke[seg].x + (stroke[seg + 1].x - stroke[seg].x) * r
    const y = stroke[seg].y + (stroke[seg + 1].y - stroke[seg].y) * r
    out.push({ x: Math.round(clamp(x, -160, 1760)), y: Math.round(clamp(y, -100, 1100)) })
  }
  return out
}

function onOverlayPointerDown(e: PointerEvent) {
  if (!enabled.value) return
  const pt = svgPointFromEvent(overlaySvgEl.value, e, true)
  if (!pt) return
  if (freehandMode.value) {
    freehandStroke.value = [pt]
    overlaySvgEl.value?.setPointerCapture(e.pointerId)
    return
  }
  if (e.shiftKey && activeGroup.value.anchors.length < BACKDROP_MAX_ANCHORS) {
    const anchors = activeGroup.value.anchors
    const clampedPt = { x: Math.round(clamp(pt.x, -160, 1760)), y: Math.round(clamp(pt.y, -100, 1100)) }
    // Insert by vertical order when spine is primarily vertical, else append before last
    let insertAt = anchors.findIndex(a => a.y > clampedPt.y)
    if (insertAt === -1) insertAt = anchors.length
    anchors.splice(insertAt, 0, clampedPt)
    markDirtyAndCompile(true)
  }
}

function onOverlayPointerMove(e: PointerEvent) {
  if (!freehandMode.value || freehandStroke.value.length === 0) return
  const pt = svgPointFromEvent(overlaySvgEl.value, e)
  if (!pt) return
  const last = freehandStroke.value[freehandStroke.value.length - 1]
  if (Math.hypot(pt.x - last.x, pt.y - last.y) >= 8) {
    freehandStroke.value = [...freehandStroke.value, pt]
  }
}

function onOverlayPointerUp() {
  if (!freehandMode.value || freehandStroke.value.length === 0) return
  if (freehandStroke.value.length >= 2) {
    activeGroup.value.anchors = resamplePolylineToAnchors(freehandStroke.value, 8)
    markDirtyAndCompile(true)
  }
  freehandStroke.value = []
  freehandMode.value = false
}

// Mobile ViewBox interactive cropper
function startCropDrag(mode: 'move' | 'nw' | 'ne' | 'sw' | 'se', e: PointerEvent) {
  e.stopPropagation()
  const pt = svgPointFromEvent(cropSvgEl.value, e, true)
  if (!pt) return
  cropDrag.value = {
    mode,
    startX: pt.x,
    startY: pt.y,
    initial: [...source.value.mobileViewBox],
  }
  ;(e.currentTarget as Element).setPointerCapture(e.pointerId)
}

function moveCropDrag(e: PointerEvent) {
  if (!cropDrag.value) return
  const pt = svgPointFromEvent(cropSvgEl.value, e)
  if (!pt) return
  const dx = pt.x - cropDrag.value.startX
  const dy = pt.y - cropDrag.value.startY
  let [vx, vy, vw, vh] = cropDrag.value.initial
  const minW = 80
  const minH = 80

  if (cropDrag.value.mode === 'move') {
    vx = clamp(Math.round(vx + dx), 0, BACKDROP_LOGICAL_WIDTH - vw)
    vy = clamp(Math.round(vy + dy), 0, BACKDROP_LOGICAL_HEIGHT - vh)
  } else {
    let left = vx
    let right = vx + vw
    let top = vy
    let bottom = vy + vh
    if (cropDrag.value.mode === 'nw' || cropDrag.value.mode === 'sw') {
      left = clamp(Math.round(left + dx), 0, right - minW)
    }
    if (cropDrag.value.mode === 'ne' || cropDrag.value.mode === 'se') {
      right = clamp(Math.round(right + dx), left + minW, BACKDROP_LOGICAL_WIDTH)
    }
    if (cropDrag.value.mode === 'nw' || cropDrag.value.mode === 'ne') {
      top = clamp(Math.round(top + dy), 0, bottom - minH)
    }
    if (cropDrag.value.mode === 'sw' || cropDrag.value.mode === 'se') {
      bottom = clamp(Math.round(bottom + dy), top + minH, BACKDROP_LOGICAL_HEIGHT)
    }
    vx = left
    vy = top
    vw = right - left
    vh = bottom - top
  }

  source.value.mobileViewBox = [vx, vy, vw, vh]
  markDirtyAndCompile()
}

function endCropDrag() {
  cropDrag.value = null
}

// JSON source panel
function toggleJsonPanel() {
  showJsonPanel.value = !showJsonPanel.value
  if (showJsonPanel.value) syncJsonFromSource()
}

async function copyJsonSource() {
  syncJsonFromSource()
  try {
    await navigator.clipboard.writeText(jsonDraft.value)
    jsonCopied.value = true
    setTimeout(() => { jsonCopied.value = false }, 2000)
  } catch {
    jsonCopied.value = false
  }
}

function applyJsonSource() {
  jsonError.value = ''
  try {
    const raw = JSON.parse(jsonDraft.value)
    const normalized = normalizeBackdropSource(raw)
    if (!normalized) {
      jsonError.value = t('author.articleBackdrop.jsonInvalid')
      return
    }
    source.value = markSculptOpsRaw(normalized)
    enabled.value = true
    activeGroupIdx.value = 0
    selectedSegmentIdx.value = 0
    selectedBoundaryIdx.value = 0
    sculptUndoStack.value = []
    sculptRedoStack.value = []
    sculptLivePaths.value = null
    markDirtyAndCompile(true)
  } catch {
    jsonError.value = t('author.articleBackdrop.jsonInvalid')
  }
}

// Persistence & close flow
async function persistBackdrop(publish = false): Promise<boolean> {
  if (!props.canChange || saving.value) return false
  saveError.value = ''
  saving.value = true
  try {
    const payload: BackdropEdit = enabled.value && compiledPack.value
      ? {
          enabled: true,
          schemaVersion: 1,
          sourceJson: JSON.stringify(source.value),
          bakedPack: compiledPack.value,
        }
      : {
          enabled: false,
          schemaVersion: 1,
          sourceJson: '',
          bakedPack: new Uint8Array(0),
        }
    const ok = await props.saveBackdrop(payload, { publish })
    if (ok) {
      dirty.value = false
      confirmDiscard.value = false
      emit('saved')
      if (publish) {
        emit('published')
        emit('close')
      }
    }
    return ok
  } catch {
    saveError.value = t('author.articleBackdrop.loadFailed')
    return false
  } finally {
    saving.value = false
  }
}

async function handleSave() {
  await persistBackdrop(false)
}

async function handleSaveAndPublish() {
  await persistBackdrop(true)
}

function requestClose() {
  if (saving.value) return
  if (dirty.value && !confirmDiscard.value) {
    confirmDiscard.value = true
    return
  }
  confirmDiscard.value = false
  emit('close')
}

function discardAndClose() {
  dirty.value = false
  confirmDiscard.value = false
  emit('close')
}

watch(() => props.open, async (isOpen) => {
  const el = dialogEl.value
  if (isOpen) {
    void initBackdropWasm()
    ensureCompiler().prewarm()
    previewTheme.value = detectCurrentDocumentTheme()
    await nextTick()
    if (el && !el.open) el.showModal()
    updateDesktopScale()
    void loadInitialBackdrop()
  } else {
    loadAbort.abort()
    if (el?.open) el.close()
  }
}, { immediate: true })

watch(previewDevice, async () => {
  await nextTick()
  updateDesktopScale()
})

onMounted(() => {
  if (props.open && dialogEl.value && !dialogEl.value.open) {
    dialogEl.value.showModal()
  }
  if (typeof ResizeObserver !== 'undefined') {
    resizeObserver = new ResizeObserver(() => updateDesktopScale())
    if (desktopHostEl.value) resizeObserver.observe(desktopHostEl.value)
  }
  window.addEventListener('resize', invalidateCachedRects, { passive: true })
  window.addEventListener('scroll', invalidateCachedRects, { passive: true, capture: true })
  updateDesktopScale()
})

watch(desktopHostEl, (el, prev) => {
  if (resizeObserver && prev) resizeObserver.unobserve(prev)
  if (resizeObserver && el) {
    resizeObserver.observe(el)
    updateDesktopScale()
  }
})

watch([activeTool, brushRadius, () => sculptConfig.value.mirrorDefault], () => {
  syncSculptReticleDom()
})

onBeforeUnmount(() => {
  window.removeEventListener('resize', invalidateCachedRects)
  window.removeEventListener('scroll', invalidateCachedRects, true)
  if (sculptRafId !== 0 && typeof cancelAnimationFrame === 'function') {
    cancelAnimationFrame(sculptRafId)
    sculptRafId = 0
  }
  sculptDragBaseBeams = null
  cleanupToolbarFallback?.()
  cleanupToolbarFallback = null
  loadAbort.abort()
  if (compileTimer !== undefined) clearTimeout(compileTimer)
  resizeObserver?.disconnect()
  compiler?.dispose()
  compiler = null
})
</script>

<template>
  <dialog
    ref="dialogEl"
    class="backdrop-darkroom-dialog"
    :aria-label="t('author.articleBackdrop.darkroomTitle')"
    @cancel.prevent="requestClose"
    @keydown="onDialogKeydown"
  >
    <div class="backdrop-darkroom">
      <header class="darkroom-topbar">
        <div class="darkroom-topbar__left">
          <h2 class="darkroom-title">{{ t('author.articleBackdrop.darkroomTitle') }}</h2>
          <FsusButton
            size="sm"
            native-type="button"
            :variant="enabled ? 'default' : 'primary'"
            :disabled="loading || saving"
            v-bind="{ 'data-testid': 'backdrop-toggle-enabled' }"
            @click="toggleEnabled"
          >
            {{ enabled ? t('author.articleBackdrop.disable') : t('author.articleBackdrop.enable') }}
          </FsusButton>
          <FsusTag size="sm" :tone="byteMeterTone" v-bind="{ 'data-testid': 'backdrop-byte-meter' }">
            {{ byteMeterText }}
          </FsusTag>
        </div>

        <div class="darkroom-topbar__center">
          <FsusSegmentedControl
            v-if="enabled"
            :model-value="editorMode"
            :options="modeOptions"
            v-bind="{ 'data-testid': 'backdrop-mode-toggle' }"
            @update:model-value="setEditorMode"
          />
          <FsusSegmentedControl
            :model-value="previewTheme"
            :options="themeOptions"
            v-bind="{ 'data-testid': 'backdrop-theme-toggle' }"
            @update:model-value="previewTheme = $event === 'dark' ? 'dark' : 'light'"
          />
          <FsusSegmentedControl
            :model-value="previewDevice"
            :options="deviceOptions"
            v-bind="{ 'data-testid': 'backdrop-device-toggle' }"
            @update:model-value="previewDevice = $event === 'mobile' ? 'mobile' : 'desktop'"
          />
          <FsusButton
            v-if="enabled && previewDevice === 'desktop' && editorMode === 'sculpt'"
            size="sm"
            :variant="inkBoost ? 'default' : 'ghost'"
            native-type="button"
            v-bind="{ 'aria-pressed': inkBoost, 'data-testid': 'backdrop-ink-boost' }"
            @click="inkBoost = !inkBoost"
          >
            {{ t('author.articleBackdrop.inkBoost') }}
          </FsusButton>
          <FsusButton
            v-if="enabled && previewDevice === 'desktop' && editorMode === 'formula'"
            size="sm"
            variant="ghost"
            native-type="button"
            v-bind="{ 'aria-pressed': showGuides }"
            @click="showGuides = !showGuides"
          >
            {{ t('author.articleBackdrop.guides') }}
          </FsusButton>
          <FsusButton
            v-if="enabled"
            size="sm"
            variant="ghost"
            native-type="button"
            v-bind="{ 'aria-pressed': showJsonPanel, 'data-testid': 'backdrop-json-toggle' }"
            @click="toggleJsonPanel"
          >
            {{ t('author.articleBackdrop.jsonSource') }}
          </FsusButton>
        </div>

        <div class="darkroom-topbar__right">
          <FsusButton
            size="sm"
            native-type="button"
            :loading="saving"
            :disabled="!canSave"
            v-bind="{ 'data-testid': 'backdrop-save-btn' }"
            @click="handleSave"
          >
            {{ t('author.articleBackdrop.save') }}
          </FsusButton>
          <FsusButton
            size="sm"
            variant="primary"
            native-type="button"
            :loading="saving"
            :disabled="!canSaveAndPublish"
            v-bind="{ 'data-testid': 'backdrop-save-publish-btn' }"
            @click="handleSaveAndPublish"
          >
            {{ t('author.articleBackdrop.saveAndPublish') }}
          </FsusButton>
          <FsusButton
            size="sm"
            variant="ghost"
            native-type="button"
            :disabled="saving"
            v-bind="{ 'data-testid': 'backdrop-close-btn' }"
            @click="requestClose"
          >
            {{ t('author.articleBackdrop.close') }}
          </FsusButton>
        </div>
      </header>

      <div v-if="confirmDiscard" class="darkroom-discard-bar" role="alert">
        <span>{{ t('author.articleBackdrop.discardConfirm') }}</span>
        <div class="darkroom-discard-bar__actions">
          <FsusButton size="sm" native-type="button" @click="confirmDiscard = false">
            {{ t('author.articleBackdrop.keepEditing') }}
          </FsusButton>
          <FsusButton size="sm" variant="danger" native-type="button" @click="discardAndClose">
            {{ t('author.articleBackdrop.discardChanges') }}
          </FsusButton>
        </div>
      </div>

      <div class="darkroom-workspace">
        <!-- Main WYSIWYG Preview Stage -->
        <section ref="desktopHostEl" class="darkroom-stage" v-bind="{ 'data-device': previewDevice }">
          <!-- Desktop Preview + Sculpt Vertical Toolbar OR Formula Piecewise Ruler -->
          <div v-if="previewDevice === 'desktop'" class="darkroom-desktop-row">
            <div
              v-if="enabled && editorMode === 'sculpt'"
              ref="sculptToolbarEl"
              class="darkroom-sculpt-toolbar"
              role="toolbar"
              aria-orientation="vertical"
              :aria-label="t('author.articleBackdrop.toolsLabel')"
              v-bind="{ focusgroup: 'toolbar wrap block', 'data-testid': 'backdrop-sculpt-toolbar' }"
            >
              <div class="darkroom-sculpt-toolbar__group" role="group" :aria-label="t('author.articleBackdrop.toolsLabel')">
                <button
                  v-for="tool in sculptTools"
                  :key="tool.id"
                  type="button"
                  class="darkroom-tool-btn"
                  :aria-pressed="activeTool === tool.id ? 'true' : 'false'"
                  :title="`${tool.label} (${tool.key}) — ${tool.hint}`"
                  :data-testid="`backdrop-tool-${tool.id}`"
                  @click="selectSculptTool(tool.id)"
                >
                  <svg class="darkroom-tool-btn__icon" viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="1.6" stroke-linecap="round" stroke-linejoin="round" aria-hidden="true">
                    <template v-if="tool.id === 'push'">
                      <path d="M5 4c0 5 6 5 6 8s-6 3-6 8" />
                      <path d="M11 4c0 5 6 5 6 8s-6 3-6 8" />
                      <path d="M15 12h6m-2.5-2.5L21 12l-2.5 2.5" />
                    </template>
                    <template v-else-if="tool.id === 'pinch'">
                      <path d="M6 4c0 5 4 6 4 8s-4 3-4 8" />
                      <path d="M18 4c0 5-4 6-4 8s4 3 4 8" />
                      <path d="M3 12h4m10 0h4" />
                    </template>
                    <template v-else-if="tool.id === 'fold'">
                      <path d="M8 4v7l8 9" />
                      <path d="M4 11h16" stroke-dasharray="2.5 2.5" />
                    </template>
                    <template v-else-if="tool.id === 'slice'">
                      <path d="M7 4v6" />
                      <path d="M11 4v6" />
                      <path d="M13 14v6" />
                      <path d="M17 14v6" />
                      <path d="M3 12h18" stroke-dasharray="3 2.5" />
                    </template>
                    <template v-else-if="tool.id === 'ripple'">
                      <path d="M7 4c3 2.5-3 5.5 0 8s3 5.5 0 8" />
                      <path d="M13 4c3 2.5-3 5.5 0 8s3 5.5 0 8" />
                      <path d="M19 4c3 2.5-3 5.5 0 8s3 5.5 0 8" />
                    </template>
                    <template v-else>
                      <path d="M6 4v5m0 6v5" />
                      <path d="M18 4v5m0 6v5" />
                      <circle cx="12" cy="12" r="4.5" stroke-dasharray="2.5 2.5" />
                    </template>
                  </svg>
                  <span class="darkroom-tool-btn__label">{{ tool.label }}</span>
                </button>
              </div>

              <span role="separator" aria-orientation="horizontal" class="darkroom-sculpt-toolbar__sep" />

              <div class="darkroom-sculpt-toolbar__group" role="group" :aria-label="t('author.articleBackdrop.undo')">
                <button
                  type="button"
                  class="darkroom-tool-btn darkroom-tool-btn--action"
                  :aria-disabled="!canUndoSculpt ? 'true' : undefined"
                  :aria-label="t('author.articleBackdrop.undo')"
                  :title="`${t('author.articleBackdrop.undo')} (Cmd/Ctrl+Z)`"
                  data-testid="backdrop-sculpt-undo"
                  @click="canUndoSculpt && undoSculpt()"
                >
                  <svg class="darkroom-tool-btn__icon" viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="1.6" stroke-linecap="round" stroke-linejoin="round" aria-hidden="true">
                    <path d="M9 14L4 9l5-5" />
                    <path d="M4 9h10.5a5.5 5.5 0 0 1 0 11H11" />
                  </svg>
                  <span class="darkroom-tool-btn__label">{{ t('author.articleBackdrop.undo') }}</span>
                </button>
                <button
                  type="button"
                  class="darkroom-tool-btn darkroom-tool-btn--action"
                  :aria-disabled="!canRedoSculpt ? 'true' : undefined"
                  :aria-label="t('author.articleBackdrop.redo')"
                  :title="`${t('author.articleBackdrop.redo')} (Cmd/Ctrl+Shift+Z)`"
                  data-testid="backdrop-sculpt-redo"
                  @click="canRedoSculpt && redoSculpt()"
                >
                  <svg class="darkroom-tool-btn__icon" viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="1.6" stroke-linecap="round" stroke-linejoin="round" aria-hidden="true">
                    <path d="M15 14l5-5-5-5" />
                    <path d="M20 9H9.5a5.5 5.5 0 0 0 0 11H13" />
                  </svg>
                  <span class="darkroom-tool-btn__label">{{ t('author.articleBackdrop.redo') }}</span>
                </button>
              </div>
            </div>
            <p class="visually-hidden" role="status" aria-live="polite">{{ toolbarStatusMsg }}</p>

            <aside
              v-if="enabled && editorMode === 'formula'"
              class="darkroom-ruler"
              :style="{ height: `${Math.round(BACKDROP_LOGICAL_HEIGHT * desktopScale)}px` }"
              :title="t('author.articleBackdrop.rulerHint')"
              data-testid="backdrop-ruler"
            >
              <div ref="rulerTrackEl" class="darkroom-ruler__track" @click="onRulerTrackClick">
                <button
                  v-for="seg in segmentIntervals"
                  :key="seg.index"
                  type="button"
                  class="darkroom-ruler__segment"
                  :class="{
                    'is-selected': selectedSegmentIdx === seg.index,
                    'is-empty': seg.empty,
                  }"
                  :style="{
                    top: `${seg.t0 * 100}%`,
                    height: `${(seg.t1 - seg.t0) * 100}%`,
                  }"
                  @click.stop="selectedSegmentIdx = seg.index"
                >
                  <span>S{{ seg.index + 1 }}</span>
                </button>

                <button
                  v-for="(b, idx) in activeGroup.boundaries"
                  :key="idx"
                  type="button"
                  class="darkroom-ruler__handle"
                  :class="{
                    'is-selected': selectedBoundaryIdx === idx,
                    'is-dragging': draggingBoundaryIdx === idx,
                  }"
                  :style="{ top: `${b.t * 100}%` }"
                  :aria-label="`Breakpoint t=${b.t.toFixed(2)} (${b.join})`"
                  :data-testid="`backdrop-boundary-handle-${idx}`"
                  @click.stop="selectedBoundaryIdx = idx"
                  @pointerdown="startBoundaryDrag(idx, $event)"
                  @pointermove="moveBoundaryDrag(idx, $event)"
                  @pointerup="endBoundaryDrag(idx)"
                  @pointercancel="endBoundaryDrag(idx)"
                  @keydown="onBoundaryKeydown(idx, $event)"
                >
                  <span class="darkroom-ruler__badge">{{ b.t.toFixed(2) }}</span>
                </button>
              </div>
            </aside>

            <div
              class="darkroom-desktop-frame-shell"
              :style="{
                width: `${Math.round(BACKDROP_LOGICAL_WIDTH * desktopScale)}px`,
                height: `${Math.round(BACKDROP_LOGICAL_HEIGHT * desktopScale)}px`,
              }"
            >
              <div
                class="darkroom-desktop-canvas"
                v-bind="{
                  'data-fsus-theme': previewTheme,
                  'data-testid': 'backdrop-desktop-preview',
                  'data-ink-boost': editorMode === 'sculpt' && inkBoost ? '1' : '0',
                }"
                :style="{
                  transform: `scale(${desktopScale})`,
                  colorScheme: `only ${previewTheme}`,
                }"
              >
                <div class="darkroom-sim-header">
                  <div class="darkroom-sim-header__bar">
                    <span class="darkroom-sim-header__brand">{{ siteTitle }}</span>
                  </div>
                </div>

                <!-- 60fps live polyline layer while actively sculpting; seamlessly replaced by baked FBP1 pack on settle -->
                <div
                  v-if="enabled && editorMode === 'sculpt' && sculptLivePaths"
                  class="article-backdrop"
                  v-bind="{
                    'data-fsus-article-backdrop': '',
                    'data-backdrop-tone': source.tone,
                    'data-has-cover': coverSrc ? '1' : '0',
                    'data-preview-mode': 'desktop',
                  }"
                  :style="{ '--fsusblog-backdrop-intensity': source.intensity.toFixed(4) }"
                  aria-hidden="true"
                >
                  <svg
                    ref="sculptLiveSvgEl"
                    class="article-backdrop__svg"
                    viewBox="0 0 1600 1000"
                    preserveAspectRatio="xMidYMid slice"
                    fill="none"
                    stroke="currentColor"
                    stroke-width="1"
                    focusable="false"
                  >
                    <path
                      v-for="(p, idx) in sculptLivePaths"
                      :key="idx"
                      :d="p.d"
                      vector-effect="non-scaling-stroke"
                      stroke-linecap="butt"
                      stroke-linejoin="miter"
                      :stroke-opacity="p.strokeOpacity"
                    />
                  </svg>
                </div>
                <ArticleBackdrop
                  v-else-if="enabled && compiledPack"
                  :pack="compiledPack"
                  :decoded="compiledDecoded"
                  preview-mode="desktop"
                  :has-cover="Boolean(coverSrc)"
                />

                <div class="darkroom-desktop-scroll">
                  <article class="reading-column editorial-page article-body" v-bind="{ 'data-fsus-surface': 'reading' }">
                    <img v-if="coverSrc" :src="coverSrc" :alt="t('reading.cover')" class="article-cover">
                    <div class="article-header-band" v-bind="{ 'data-has-cover': coverSrc ? '1' : '0' }">
                      <header class="editorial-rule">
                        <h1>{{ draftTitle.trim() || t('author.write.untitledDraft') }}</h1>
                      </header>
                    </div>
                    <div class="blog-markdown blog-markdown--article">
                      <ArticleMarkdownScope v-if="nativeMarkdown">
                        <FsusMarkdownRenderer :content="draftBody || ''" mode="article" />
                      </ArticleMarkdownScope>
                      <pre v-else class="article-source">{{ draftBody }}</pre>
                    </div>
                  </article>
                </div>

                <!-- Direct Sculpting Canvas Overlay (60fps Liquify / Fold / Slice / Ripple / Erase) -->
                <svg
                  v-if="enabled && editorMode === 'sculpt'"
                  ref="sculptOverlaySvgEl"
                  class="darkroom-sculpt-overlay"
                  :class="{ 'is-line-tool': sculptIsLineTool }"
                  viewBox="0 0 1600 1000"
                  preserveAspectRatio="none"
                  v-bind="{ 'data-testid': 'backdrop-sculpt-canvas' }"
                  @pointerdown="onSculptPointerDown"
                  @pointermove="onSculptPointerMove"
                  @pointerup="onSculptPointerUp"
                  @pointercancel="onSculptPointerUp"
                  @pointerleave="onSculptPointerLeave"
                  @wheel="onSculptWheel"
                >
                  <!-- Subtle 760px reading-column safe rails -->
                  <line x1="420" y1="93" x2="420" y2="1000" class="darkroom-guide-col" />
                  <line x1="1180" y1="93" x2="1180" y2="1000" class="darkroom-guide-col" />

                  <!-- Brush reticle + mirrored ghost ring (updated directly in rAF, zero VDOM re-renders) -->
                  <circle
                    ref="reticleEl"
                    cx="0"
                    cy="0"
                    r="135"
                    style="display: none"
                    class="darkroom-sculpt-reticle"
                    :class="{ 'is-void': activeTool === 'void' }"
                  />
                  <circle
                    ref="reticleMirrorEl"
                    cx="0"
                    cy="0"
                    r="135"
                    style="display: none"
                    class="darkroom-sculpt-reticle darkroom-sculpt-reticle--mirror"
                  />

                  <!-- Active fold/slice cut guide line + displacement direction vector + mirrored twin -->
                  <template v-if="sculptActiveLinePreview">
                    <line
                      :x1="sculptActiveLinePreview.x1"
                      :y1="sculptActiveLinePreview.y1"
                      :x2="sculptActiveLinePreview.x2"
                      :y2="sculptActiveLinePreview.y2"
                      class="darkroom-sculpt-cutline"
                      :class="{ 'is-slice': activeTool === 'slice' }"
                    />
                    <line
                      :x1="sculptActiveLinePreview.mx"
                      :y1="sculptActiveLinePreview.my"
                      :x2="sculptActiveLinePreview.ax"
                      :y2="sculptActiveLinePreview.ay"
                      class="darkroom-sculpt-shiftvec"
                      :class="{ 'is-slice': activeTool === 'slice' }"
                    />
                    <circle :cx="sculptActiveLinePreview.x1" :cy="sculptActiveLinePreview.y1" r="5" class="darkroom-sculpt-cutdot" />
                    <circle :cx="sculptActiveLinePreview.x2" :cy="sculptActiveLinePreview.y2" r="5" class="darkroom-sculpt-cutdot" />
                    <circle :cx="sculptActiveLinePreview.ax" :cy="sculptActiveLinePreview.ay" r="4" class="darkroom-sculpt-cutdot" />
                    <template v-if="sculptActiveLinePreview.mirror">
                      <line
                        :x1="BACKDROP_LOGICAL_WIDTH - sculptActiveLinePreview.x1"
                        :y1="sculptActiveLinePreview.y1"
                        :x2="BACKDROP_LOGICAL_WIDTH - sculptActiveLinePreview.x2"
                        :y2="sculptActiveLinePreview.y2"
                        class="darkroom-sculpt-cutline darkroom-sculpt-cutline--mirror"
                      />
                      <line
                        :x1="BACKDROP_LOGICAL_WIDTH - sculptActiveLinePreview.mx"
                        :y1="sculptActiveLinePreview.my"
                        :x2="BACKDROP_LOGICAL_WIDTH - sculptActiveLinePreview.ax"
                        :y2="sculptActiveLinePreview.ay"
                        class="darkroom-sculpt-shiftvec darkroom-sculpt-cutline--mirror"
                      />
                    </template>
                  </template>
                </svg>

                <!-- Interactive SVG Overlay for Spine, Anchors, Freehand & Alignment (Formula mode) -->
                <svg
                  v-else-if="enabled && editorMode === 'formula' && (showGuides || freehandMode)"
                  ref="overlaySvgEl"
                  class="darkroom-guide-overlay"
                  :class="{ 'is-freehand': freehandMode }"
                  viewBox="0 0 1600 1000"
                  preserveAspectRatio="none"
                  @pointerdown="onOverlayPointerDown"
                  @pointermove="onOverlayPointerMove"
                  @pointerup="onOverlayPointerUp"
                  @pointercancel="onOverlayPointerUp"
                >
                  <!-- 760px reading column & 160px feather bounds -->
                  <line x1="420" y1="93" x2="420" y2="1000" class="darkroom-guide-col" />
                  <line x1="1180" y1="93" x2="1180" y2="1000" class="darkroom-guide-col" />
                  <line x1="260" y1="93" x2="260" y2="1000" class="darkroom-guide-feather" />
                  <line x1="1340" y1="93" x2="1340" y2="1000" class="darkroom-guide-feather" />

                  <!-- Breakpoint horizontal alignment hairline -->
                  <line
                    v-if="activeAlignmentY !== null"
                    x1="0"
                    :y1="activeAlignmentY"
                    x2="1600"
                    :y2="activeAlignmentY"
                    class="darkroom-guide-breakpoint"
                  />

                  <!-- Active group guide spine -->
                  <path v-if="guideSpinePath" :d="guideSpinePath" class="darkroom-guide-spine" />

                  <!-- Freehand stroke preview -->
                  <polyline
                    v-if="freehandStroke.length > 1"
                    :points="freehandPolylinePoints"
                    class="darkroom-guide-freehand"
                  />

                  <!-- Draggable anchor handles -->
                  <g v-if="!freehandMode">
                    <g
                      v-for="(anchor, idx) in activeGroup.anchors"
                      :key="idx"
                      class="darkroom-anchor-group"
                      @pointerdown="startAnchorDrag(idx, $event)"
                      @pointermove="moveAnchorDrag(idx, $event)"
                      @pointerup="endAnchorDrag(idx)"
                      @pointercancel="endAnchorDrag(idx)"
                      @dblclick.stop="removeAnchor(idx)"
                    >
                      <circle :cx="anchor.x" :cy="anchor.y" r="14" class="darkroom-anchor-hit" />
                      <circle
                        :cx="anchor.x"
                        :cy="anchor.y"
                        r="6"
                        class="darkroom-anchor-dot"
                        :class="{ 'is-dragging': draggingAnchorIdx === idx }"
                      />
                      <text :x="anchor.x + 11" :y="anchor.y + 4" class="darkroom-anchor-label">A{{ idx }}</text>
                    </g>
                  </g>
                </svg>
              </div>
            </div>
          </div>

          <!-- Mobile Preview + Interactive mobileViewBox Cropper -->
          <div v-else class="darkroom-mobile-row">
            <div v-if="enabled" class="darkroom-cropper-card">
              <div class="darkroom-cropper-head">
                <h3>{{ t('author.articleBackdrop.mobileCropTitle') }}</h3>
                <div class="darkroom-cropper-head__right">
                  <FsusButton
                    v-if="editorMode === 'sculpt'"
                    size="sm"
                    variant="ghost"
                    native-type="button"
                    v-bind="{ 'data-testid': 'backdrop-mobile-auto-frame' }"
                    @click="autoFrameMobileViewBox"
                  >
                    {{ t('author.articleBackdrop.mobileAutoFrame') }}
                  </FsusButton>
                  <span class="darkroom-cropper-coords">
                    [{{ source.mobileViewBox.join(', ') }}]
                  </span>
                </div>
              </div>
              <p class="darkroom-cropper-hint">{{ t('author.articleBackdrop.mobileCropHint') }}</p>
              <div
                class="darkroom-cropper-canvas"
                v-bind="{ 'data-fsus-theme': previewTheme }"
                :style="{ colorScheme: `only ${previewTheme}` }"
              >
                <svg
                  ref="cropSvgEl"
                  class="darkroom-cropper-svg"
                  viewBox="0 0 1600 1000"
                  preserveAspectRatio="xMidYMid meet"
                  v-bind="{ 'data-testid': 'backdrop-mobile-cropper' }"
                >
                  <!-- Unmasked full waveform at elevated editing visibility -->
                  <g
                    v-if="compiledDecoded"
                    class="darkroom-cropper-wave"
                    v-bind="{ 'data-tone': compiledDecoded.tone }"
                  >
                    <path
                      v-for="(p, idx) in compiledDecoded.paths"
                      :key="idx"
                      :d="p.d"
                      :stroke-opacity="p.strokeOpacity ?? undefined"
                    />
                  </g>

                  <!-- Dimmed outer mask + draggable mobileViewBox frame -->
                  <rect
                    :x="source.mobileViewBox[0]"
                    :y="source.mobileViewBox[1]"
                    :width="source.mobileViewBox[2]"
                    :height="source.mobileViewBox[3]"
                    class="darkroom-crop-rect"
                    @pointerdown="startCropDrag('move', $event)"
                    @pointermove="moveCropDrag"
                    @pointerup="endCropDrag"
                    @pointercancel="endCropDrag"
                  />
                  <circle
                    :cx="source.mobileViewBox[0]"
                    :cy="source.mobileViewBox[1]"
                    r="16"
                    class="darkroom-crop-corner"
                    @pointerdown="startCropDrag('nw', $event)"
                    @pointermove="moveCropDrag"
                    @pointerup="endCropDrag"
                    @pointercancel="endCropDrag"
                  />
                  <circle
                    :cx="source.mobileViewBox[0] + source.mobileViewBox[2]"
                    :cy="source.mobileViewBox[1]"
                    r="16"
                    class="darkroom-crop-corner"
                    @pointerdown="startCropDrag('ne', $event)"
                    @pointermove="moveCropDrag"
                    @pointerup="endCropDrag"
                    @pointercancel="endCropDrag"
                  />
                  <circle
                    :cx="source.mobileViewBox[0]"
                    :cy="source.mobileViewBox[1] + source.mobileViewBox[3]"
                    r="16"
                    class="darkroom-crop-corner"
                    @pointerdown="startCropDrag('sw', $event)"
                    @pointermove="moveCropDrag"
                    @pointerup="endCropDrag"
                    @pointercancel="endCropDrag"
                  />
                  <circle
                    :cx="source.mobileViewBox[0] + source.mobileViewBox[2]"
                    :cy="source.mobileViewBox[1] + source.mobileViewBox[3]"
                    r="16"
                    class="darkroom-crop-corner"
                    @pointerdown="startCropDrag('se', $event)"
                    @pointermove="moveCropDrag"
                    @pointerup="endCropDrag"
                    @pointercancel="endCropDrag"
                  />
                </svg>
              </div>
            </div>

            <div
              class="darkroom-phone-frame"
              v-bind="{ 'data-fsus-theme': previewTheme, 'data-testid': 'backdrop-mobile-preview' }"
              :style="{ colorScheme: `only ${previewTheme}` }"
            >
              <div class="darkroom-phone-header">
                <span class="darkroom-phone-header__brand">{{ siteTitle }}</span>
              </div>
              <div class="darkroom-phone-body">
                <article class="reading-column editorial-page article-body darkroom-phone-article" v-bind="{ 'data-fsus-surface': 'reading' }">
                  <img v-if="coverSrc" :src="coverSrc" :alt="t('reading.cover')" class="article-cover">
                  <div class="article-header-band" v-bind="{ 'data-has-cover': coverSrc ? '1' : '0' }">
                    <ArticleBackdrop
                      v-if="enabled && compiledPack"
                      :pack="compiledPack"
                      :decoded="compiledDecoded"
                      preview-mode="mobile"
                      :has-cover="Boolean(coverSrc)"
                    />
                    <header class="editorial-rule">
                      <h1>{{ draftTitle.trim() || t('author.write.untitledDraft') }}</h1>
                    </header>
                  </div>
                  <div class="blog-markdown blog-markdown--article">
                    <ArticleMarkdownScope v-if="nativeMarkdown">
                      <FsusMarkdownRenderer :content="draftBody || ''" mode="article" />
                    </ArticleMarkdownScope>
                    <pre v-else class="article-source">{{ draftBody }}</pre>
                  </div>
                </article>
              </div>
            </div>
          </div>
        </section>

        <!-- Right Studio Inspector -->
        <aside class="darkroom-inspector">
          <FsusAlert v-if="loadError" :title="loadError" tone="danger" :closable="false" :show-icon="false" />
          <FsusAlert v-if="saveError" :title="saveError" tone="danger" :closable="false" :show-icon="false" />

          <div v-if="!enabled" class="darkroom-empty">
            <p class="darkroom-empty__hint">{{ t('author.articleBackdrop.emptyStateHint') }}</p>
            <FsusButton variant="primary" size="sm" native-type="button" @click="toggleEnabled">
              {{ t('author.articleBackdrop.enable') }}
            </FsusButton>
          </div>

          <template v-else>
            <!-- Compile Status / Error Diagnostics -->
            <div v-if="compileError" class="darkroom-error-box" role="alert" data-testid="backdrop-compile-error">
              <div class="darkroom-error-box__head">
                <strong>{{ compileError.code }}</strong>
                <span v-if="compileError.groupId">{{ compileError.groupId }}</span>
                <span v-if="compileError.segmentIndex !== undefined">S{{ compileError.segmentIndex + 1 }}</span>
                <span v-if="compileError.field">{{ compileError.field }}</span>
                <span v-if="compileError.column !== undefined">col {{ compileError.column }}</span>
              </div>
              <p class="darkroom-error-box__msg">{{ compileError.message }}</p>
            </div>
            <div v-else-if="compileStats" class="darkroom-stats-row" data-testid="backdrop-compile-stats">
              <span>{{ compileStats.pathCount }} paths</span>
              <span>{{ compileStats.subpathCount }} sub</span>
              <span>{{ compileStats.cubicCount }} cubics</span>
              <span>{{ compileStats.elapsedMs.toFixed(1) }} ms</span>
            </div>

            <!-- JSON Source Drawer -->
            <section v-if="showJsonPanel" class="darkroom-panel darkroom-json-panel">
              <div class="darkroom-panel__head">
                <h4>{{ t('author.articleBackdrop.jsonSource') }}</h4>
                <div class="darkroom-panel__actions">
                  <FsusButton size="sm" variant="ghost" native-type="button" @click="copyJsonSource">
                    {{ jsonCopied ? t('author.articleBackdrop.jsonCopied') : t('author.articleBackdrop.copyJson') }}
                  </FsusButton>
                  <FsusButton size="sm" variant="primary" native-type="button" v-bind="{ 'data-testid': 'backdrop-json-apply' }" @click="applyJsonSource">
                    {{ t('author.articleBackdrop.applyJson') }}
                  </FsusButton>
                </div>
              </div>
              <textarea
                v-model="jsonDraft"
                class="darkroom-json-textarea"
                rows="10"
                spellcheck="false"
                data-testid="backdrop-json-textarea"
              />
              <p v-if="jsonError" class="darkroom-field-error" role="alert">{{ jsonError }}</p>
            </section>

            <!-- Visual Sculpt Studio Inspector (Zero Formulas) -->
            <template v-if="editorMode === 'sculpt'">
              <!-- Active Brush Controls -->
              <section class="darkroom-panel" data-testid="backdrop-sculpt-panel">
                <div class="darkroom-panel__head">
                  <h4>{{ activeToolInfo.label }}</h4>
                  <span class="darkroom-stroke-badge" data-testid="backdrop-sculpt-stroke-count">
                    {{ t('author.articleBackdrop.strokeCount', { count: sculptStrokeCount }) }}
                  </span>
                </div>
                <p class="darkroom-note">{{ activeToolInfo.hint }}</p>

                <div v-if="activeTool === 'pinch'" class="darkroom-field">
                  <FsusSegmentedControl
                    :model-value="pinchDirection"
                    :options="pinchDirOptions"
                    v-bind="{ 'data-testid': 'backdrop-pinch-dir' }"
                    @update:model-value="pinchDirection = $event === 'out' ? 'out' : 'in'"
                  />
                </div>

                <div class="darkroom-field-row">
                  <label class="darkroom-label" for="sculpt-brush-radius">
                    {{ t('author.articleBackdrop.brushSize') }}
                    <span class="darkroom-value">{{ brushRadius }} px</span>
                  </label>
                  <input
                    id="sculpt-brush-radius"
                    type="range"
                    min="35"
                    max="320"
                    step="5"
                    :value="brushRadius"
                    @input="setBrushRadius"
                  >
                </div>

                <div v-if="activeTool !== 'void'" class="darkroom-field-row">
                  <label class="darkroom-label" for="sculpt-brush-strength">
                    {{ t('author.articleBackdrop.brushStrength') }}
                    <span class="darkroom-value">{{ Math.round(brushStrength * 100) }}%</span>
                  </label>
                  <input
                    id="sculpt-brush-strength"
                    type="range"
                    min="0.2"
                    max="1.4"
                    step="0.05"
                    :value="brushStrength"
                    @input="setBrushStrength"
                  >
                </div>

                <template v-if="activeTool === 'ripple'">
                  <div class="darkroom-field-row">
                    <label class="darkroom-label" for="sculpt-ripple-amp">
                      {{ t('author.articleBackdrop.rippleAmplitude') }}
                      <span class="darkroom-value">{{ rippleAmplitude }} px</span>
                    </label>
                    <input
                      id="sculpt-ripple-amp"
                      type="range"
                      min="6"
                      max="72"
                      step="2"
                      :value="rippleAmplitude"
                      @input="setRippleAmplitude"
                    >
                  </div>
                  <div class="darkroom-field-row">
                    <label class="darkroom-label" for="sculpt-ripple-wave">
                      {{ t('author.articleBackdrop.rippleWavelength') }}
                      <span class="darkroom-value">{{ rippleWavelength }} px</span>
                    </label>
                    <input
                      id="sculpt-ripple-wave"
                      type="range"
                      min="40"
                      max="240"
                      step="5"
                      :value="rippleWavelength"
                      @input="setRippleWavelength"
                    >
                  </div>
                </template>

                <label class="darkroom-checkbox">
                  <input
                    type="checkbox"
                    :checked="sculptConfig.mirrorDefault"
                    data-testid="backdrop-sculpt-mirror"
                    @change="setSculptMirror"
                  >
                  <span>{{ t('author.articleBackdrop.mirrorSymmetry') }}</span>
                </label>

                <div class="darkroom-spine-actions">
                  <FsusButton
                    size="sm"
                    variant="ghost"
                    native-type="button"
                    :disabled="!canUndoSculpt"
                    @click="undoSculpt"
                  >
                    {{ t('author.articleBackdrop.undo') }}
                  </FsusButton>
                  <FsusButton
                    size="sm"
                    variant="ghost"
                    native-type="button"
                    :disabled="!canRedoSculpt"
                    @click="redoSculpt"
                  >
                    {{ t('author.articleBackdrop.redo') }}
                  </FsusButton>
                  <FsusButton
                    size="sm"
                    variant="ghost"
                    native-type="button"
                    :disabled="sculptStrokeCount === 0"
                    v-bind="{ 'data-testid': 'backdrop-sculpt-clear' }"
                    @click="clearSculptStrokes"
                  >
                    {{ t('author.articleBackdrop.clearStrokes') }}
                  </FsusButton>
                </div>

                <p class="darkroom-vars-hint">{{ t('author.articleBackdrop.sculptShortcuts') }}</p>
              </section>

              <!-- Base Skeleton -->
              <section class="darkroom-panel">
                <div class="darkroom-panel__head">
                  <h4>{{ t('author.articleBackdrop.skeletonTitle') }}</h4>
                </div>
                <div class="darkroom-choice-grid" role="group" :aria-label="t('author.articleBackdrop.skeletonTitle')">
                  <button
                    v-for="opt in skeletonOptions"
                    :key="opt.id"
                    type="button"
                    class="darkroom-choice-btn darkroom-choice-btn--glyph"
                    :aria-pressed="sculptConfig.skeleton === opt.id ? 'true' : 'false'"
                    :data-testid="`backdrop-skeleton-${opt.id}`"
                    @click="setSculptSkeleton(opt.id)"
                  >
                    <svg class="darkroom-skeleton-glyph" viewBox="0 0 18 16" fill="none" stroke="currentColor" stroke-width="1.2" aria-hidden="true">
                      <template v-if="opt.id === 'dual-vertical'">
                        <path d="M2 2v12M4.5 2v12M13.5 2v12M16 2v12" />
                      </template>
                      <template v-else-if="opt.id === 'dual-arc'">
                        <path d="M4.5 2C2 5 2 11 4.5 14M2.5 2C.8 5 .8 11 2.5 14M13.5 2c2.5 3 2.5 9 0 12M15.5 2c1.7 3 1.7 9 0 12" />
                      </template>
                      <template v-else-if="opt.id === 'right-wing'">
                        <path d="M11 2v12M13.5 2v12M16 2v12" />
                      </template>
                      <template v-else>
                        <path d="M1.5 14L5.5 2M4 14L8 2M10 2l4 12M12.5 2l4 12" />
                      </template>
                    </svg>
                    <span>{{ opt.label }}</span>
                  </button>
                </div>
              </section>

              <!-- Line Texture -->
              <section class="darkroom-panel">
                <div class="darkroom-panel__head">
                  <h4>{{ t('author.articleBackdrop.textureTitle') }}</h4>
                </div>

                <div class="darkroom-field-row">
                  <label class="darkroom-label" for="sculpt-lines-count">
                    {{ t('author.articleBackdrop.linesPerWing') }}
                    <span class="darkroom-value">{{ sculptConfig.linesPerWing }}</span>
                  </label>
                  <input
                    id="sculpt-lines-count"
                    type="range"
                    min="3"
                    max="24"
                    step="1"
                    :value="sculptConfig.linesPerWing"
                    data-testid="backdrop-sculpt-lines"
                    @input="setSculptLines"
                  >
                </div>

                <div class="darkroom-field-row">
                  <label class="darkroom-label" for="sculpt-wing-width">
                    {{ t('author.articleBackdrop.wingWidth') }}
                    <span class="darkroom-value">{{ sculptConfig.wingWidth }} px</span>
                  </label>
                  <input
                    id="sculpt-wing-width"
                    type="range"
                    min="60"
                    max="320"
                    step="5"
                    :value="sculptConfig.wingWidth"
                    @input="setSculptWingWidth"
                  >
                </div>

                <div class="darkroom-field">
                  <span class="darkroom-label">{{ t('author.articleBackdrop.spacingLabel') }}</span>
                  <div class="darkroom-choice-row" role="group" :aria-label="t('author.articleBackdrop.spacingLabel')">
                    <button
                      v-for="opt in spacingOptions"
                      :key="opt.id"
                      type="button"
                      class="darkroom-choice-btn"
                      :aria-pressed="sculptConfig.spacing === opt.id ? 'true' : 'false'"
                      @click="setSculptSpacing(opt.id)"
                    >
                      {{ opt.label }}
                    </button>
                  </div>
                </div>

                <div class="darkroom-field">
                  <span class="darkroom-label">{{ t('author.articleBackdrop.fadeLabel') }}</span>
                  <div class="darkroom-choice-row" role="group" :aria-label="t('author.articleBackdrop.fadeLabel')">
                    <button
                      v-for="opt in fadeOptions"
                      :key="opt.id"
                      type="button"
                      class="darkroom-choice-btn"
                      :aria-pressed="sculptConfig.fade === opt.id ? 'true' : 'false'"
                      @click="setSculptFade(opt.id)"
                    >
                      {{ opt.label }}
                    </button>
                  </div>
                </div>
              </section>

              <!-- Tone & Intensity -->
              <section class="darkroom-panel">
                <div class="darkroom-field">
                  <FsusSegmentedControl
                    :model-value="source.tone"
                    :options="toneOptions"
                    v-bind="{ 'data-testid': 'backdrop-tone-toggle' }"
                    @update:model-value="setTone"
                  />
                </div>

                <div class="darkroom-field-row">
                  <label class="darkroom-label" for="backdrop-intensity">
                    {{ t('author.articleBackdrop.intensity') }}
                    <span class="darkroom-value">{{ source.intensity.toFixed(2) }} ({{ effectiveCeilingPct }}%)</span>
                  </label>
                  <input
                    id="backdrop-intensity"
                    type="range"
                    min="0.3"
                    max="1"
                    step="0.05"
                    :value="source.intensity"
                    @input="setIntensity"
                  >
                </div>
              </section>
            </template>

            <!-- Formula Mode Inspector (Advanced Piecewise Equations) -->
            <template v-else>
            <!-- Global Optical Settings -->
            <section class="darkroom-panel">
              <div class="darkroom-field">
                <FsusSegmentedControl
                  :model-value="source.tone"
                  :options="toneOptions"
                  v-bind="{ 'data-testid': 'backdrop-tone-toggle' }"
                  @update:model-value="setTone"
                />
              </div>

              <div class="darkroom-field-row">
                <label class="darkroom-label" for="backdrop-intensity">
                  {{ t('author.articleBackdrop.intensity') }}
                  <span class="darkroom-value">{{ source.intensity.toFixed(2) }} ({{ effectiveCeilingPct }}%)</span>
                </label>
                <input
                  id="backdrop-intensity"
                  type="range"
                  min="0.3"
                  max="1"
                  step="0.05"
                  :value="source.intensity"
                  @input="setIntensity"
                >
              </div>

              <div class="darkroom-field-row">
                <label class="darkroom-label" for="backdrop-tolerance">
                  {{ t('author.articleBackdrop.tolerance') }}
                  <span class="darkroom-value">{{ source.tolerance.toFixed(2) }} px</span>
                </label>
                <input
                  id="backdrop-tolerance"
                  type="range"
                  min="0.2"
                  max="4"
                  step="0.05"
                  :value="source.tolerance"
                  @input="setTolerance"
                >
              </div>

              <div class="darkroom-spine-actions">
                <FsusButton
                  size="sm"
                  native-type="button"
                  :variant="freehandMode ? 'primary' : 'default'"
                  :disabled="previewDevice !== 'desktop'"
                  @click="freehandMode = !freehandMode; freehandStroke = []"
                >
                  {{ freehandMode ? t('author.articleBackdrop.freehandStop') : t('author.articleBackdrop.freehand') }}
                </FsusButton>
                <FsusButton size="sm" variant="ghost" native-type="button" @click="resetSpine">
                  {{ t('author.articleBackdrop.resetSpine') }}
                </FsusButton>
              </div>
            </section>

            <!-- Beam Groups (1..4) -->
            <section class="darkroom-panel">
              <div class="darkroom-group-tabs">
                <button
                  v-for="(grp, idx) in source.groups"
                  :key="grp.id"
                  type="button"
                  class="darkroom-pill"
                  :class="{ 'is-active': idx === activeGroupIdx }"
                  @click="selectGroup(idx)"
                >
                  G{{ idx + 1 }}
                </button>
                <FsusButton
                  v-if="source.groups.length < BACKDROP_MAX_GROUPS"
                  size="sm"
                  variant="ghost"
                  native-type="button"
                  @click="addGroup"
                >
                  + {{ t('author.articleBackdrop.addGroup') }}
                </FsusButton>
                <FsusButton
                  v-if="source.groups.length > 1"
                  size="sm"
                  variant="ghost"
                  native-type="button"
                  @click="removeActiveGroup"
                >
                  {{ t('author.articleBackdrop.removeGroup') }}
                </FsusButton>
              </div>

              <div class="darkroom-two-col">
                <div class="darkroom-field">
                  <label class="darkroom-label" for="backdrop-beams">
                    {{ t('author.articleBackdrop.beamCount') }}
                  </label>
                  <input
                    id="backdrop-beams"
                    type="number"
                    class="darkroom-input darkroom-input--mono"
                    min="1"
                    :max="BACKDROP_MAX_BEAMS_PER_GROUP"
                    :value="activeGroup.beamCount"
                    @input="setBeamCount"
                  >
                </div>
                <div class="darkroom-field">
                  <span class="darkroom-label">Frame</span>
                  <FsusSegmentedControl
                    :model-value="activeGroup.frame"
                    :options="frameOptions"
                    @update:model-value="setFrame"
                  />
                </div>
              </div>

              <div class="darkroom-field">
                <label class="darkroom-label" for="backdrop-opacity-expr">
                  {{ t('author.articleBackdrop.opacityExpr') }}
                </label>
                <input
                  id="backdrop-opacity-expr"
                  type="text"
                  class="darkroom-input darkroom-input--mono"
                  spellcheck="false"
                  :value="activeGroup.opacityExpr"
                  @input="setOpacityExpr"
                >
              </div>
            </section>

            <!-- Piecewise Segment Editor -->
            <section class="darkroom-panel">
              <div class="darkroom-panel__head">
                <div class="darkroom-pill-row">
                  <button
                    v-for="seg in segmentIntervals"
                    :key="seg.index"
                    type="button"
                    class="darkroom-pill"
                    :class="{ 'is-active': selectedSegmentIdx === seg.index, 'is-empty': seg.empty }"
                    @click="selectedSegmentIdx = seg.index"
                  >
                    S{{ seg.index + 1 }} [{{ seg.t0.toFixed(2) }}–{{ seg.t1.toFixed(2) }}]
                  </button>
                </div>
                <FsusButton
                  size="sm"
                  variant="ghost"
                  native-type="button"
                  :disabled="activeGroup.segments.length >= BACKDROP_MAX_SEGMENTS"
                  v-bind="{ 'data-testid': 'backdrop-split-segment' }"
                  @click="splitSelectedSegment"
                >
                  {{ t('author.articleBackdrop.addBreakpoint') }}
                </FsusButton>
              </div>

              <label class="darkroom-checkbox">
                <input
                  type="checkbox"
                  :checked="activeSegment.empty"
                  data-testid="backdrop-segment-empty"
                  @change="setSegmentEmpty"
                >
                <span>{{ t('author.articleBackdrop.emptySegment') }}</span>
              </label>

              <template v-if="!activeSegment.empty">
                <div class="darkroom-field">
                  <label class="darkroom-label" for="backdrop-dx-expr">
                    {{ t('author.articleBackdrop.dxExpr') }}
                  </label>
                  <input
                    id="backdrop-dx-expr"
                    type="text"
                    class="darkroom-input darkroom-input--mono"
                    spellcheck="false"
                    :value="activeSegment.dx"
                    data-testid="backdrop-dx-input"
                    @input="setSegmentDx"
                  >
                </div>

                <div class="darkroom-field">
                  <label class="darkroom-label" for="backdrop-dy-expr">
                    {{ t('author.articleBackdrop.dyExpr') }}
                  </label>
                  <input
                    id="backdrop-dy-expr"
                    type="text"
                    class="darkroom-input darkroom-input--mono"
                    spellcheck="false"
                    :value="activeSegment.dy"
                    data-testid="backdrop-dy-input"
                    @input="setSegmentDy"
                  >
                </div>

                <div class="darkroom-field">
                  <label class="darkroom-label" for="backdrop-samples">
                    {{ t('author.articleBackdrop.samplesOverride') }}
                  </label>
                  <input
                    id="backdrop-samples"
                    type="number"
                    class="darkroom-input darkroom-input--mono"
                    min="2"
                    max="4096"
                    placeholder="auto"
                    :value="activeSegment.samples ?? ''"
                    @input="setSegmentSamples"
                  >
                </div>

                <p class="darkroom-vars-hint">
                  <code>t s i n u v pi tau</code> · <code>sx/sy/tx/ty/nx/ny(t)</code> · <code>ax/ay(k)</code> · <code>sin cos tan exp log pow abs min max clamp smoothstep lerp noise2d fbm2d ?:</code>
                </p>
              </template>
            </section>

            <!-- Breakpoint Join Controls -->
            <section v-if="activeGroup.boundaries.length > 0 && activeBoundary" class="darkroom-panel">
              <div class="darkroom-panel__head">
                <div class="darkroom-pill-row">
                  <button
                    v-for="(b, idx) in activeGroup.boundaries"
                    :key="idx"
                    type="button"
                    class="darkroom-pill"
                    :class="{ 'is-active': selectedBoundaryIdx === idx }"
                    @click="selectedBoundaryIdx = idx"
                  >
                    t{{ idx + 1 }}={{ b.t.toFixed(2) }}
                  </button>
                </div>
                <FsusButton size="sm" variant="ghost" native-type="button" @click="removeSelectedBoundary">
                  {{ t('author.articleBackdrop.removeBreakpoint') }}
                </FsusButton>
              </div>

              <div class="darkroom-field-row">
                <label class="darkroom-label" for="backdrop-boundary-t">
                  t{{ selectedBoundaryIdx + 1 }}
                  <span class="darkroom-value">{{ activeBoundary.t.toFixed(3) }}</span>
                </label>
                <input
                  id="backdrop-boundary-t"
                  type="range"
                  min="0.02"
                  max="0.98"
                  step="0.005"
                  :value="activeBoundary.t"
                  @input="setActiveBoundaryT"
                >
              </div>

              <FsusSegmentedControl
                :model-value="effectiveActiveBoundaryJoin"
                :options="joinOptions"
                v-bind="{ 'data-testid': 'backdrop-join-toggle' }"
                @update:model-value="setActiveBoundaryJoin"
              />

              <p v-if="activeBoundaryAdjacentEmpty" class="darkroom-note">
                {{ t('author.articleBackdrop.gapForcesJump') }}
              </p>

              <div v-else-if="activeBoundary.join === 'smooth'" class="darkroom-field-row">
                <label class="darkroom-label" for="backdrop-smooth-delta">
                  {{ t('author.articleBackdrop.smoothDelta') }}
                  <span class="darkroom-value">{{ activeBoundary.smoothDelta.toFixed(3) }}</span>
                </label>
                <input
                  id="backdrop-smooth-delta"
                  type="range"
                  min="0.005"
                  max="0.25"
                  step="0.005"
                  :value="activeBoundary.smoothDelta"
                  @input="setActiveBoundaryDelta"
                >
              </div>
            </section>
            </template>
          </template>
        </aside>
      </div>
    </div>
  </dialog>
</template>

<style scoped>
.backdrop-darkroom-dialog {
  padding: 0;
  border: 0;
  margin: 0;
  inline-size: 100vw;
  max-inline-size: 100vw;
  block-size: 100dvh;
  max-block-size: 100dvh;
  background: var(--fsus-page);
  color: var(--fsus-ink);
  overflow: hidden;
}
.backdrop-darkroom-dialog:modal {
  overscroll-behavior: contain;
}
.backdrop-darkroom-dialog::backdrop {
  overflow: hidden;
  overscroll-behavior: contain;
  background: color-mix(in srgb, var(--fsus-ink) 45%, transparent);
}
.backdrop-darkroom {
  display: grid;
  grid-template-rows: auto auto minmax(0, 1fr);
  inline-size: 100%;
  block-size: 100%;
  min-block-size: 0;
}
.backdrop-darkroom:not(:has(> .darkroom-discard-bar)) {
  grid-template-rows: auto minmax(0, 1fr);
}
.darkroom-topbar {
  display: flex;
  flex-wrap: wrap;
  align-items: center;
  justify-content: space-between;
  gap: var(--fsus-space-2);
  padding: var(--fsus-space-2) var(--fsus-space-3);
  border-block-end: 1px solid var(--fsus-border);
  background: var(--fsus-paper);
}
.darkroom-topbar__left,
.darkroom-topbar__center,
.darkroom-topbar__right {
  display: flex;
  flex-wrap: wrap;
  align-items: center;
  gap: var(--fsus-space-1);
}
.darkroom-title {
  margin: 0;
  font-size: var(--fsus-typography-caption-md-size);
  font-weight: 600;
  color: var(--fsus-ink);
  white-space: nowrap;
}
.darkroom-discard-bar {
  display: flex;
  flex-wrap: wrap;
  align-items: center;
  justify-content: space-between;
  gap: var(--fsus-space-2);
  padding: var(--fsus-space-2) var(--fsus-space-4);
  border-block-end: 1px solid var(--fsus-border);
  background: var(--fsus-color-fill-light);
  font-size: var(--fsus-typography-caption-md-size);
}
.darkroom-discard-bar__actions {
  display: flex;
  gap: var(--fsus-space-2);
}
.darkroom-workspace {
  display: grid;
  grid-template-columns: minmax(0, 1fr) 356px;
  min-block-size: 0;
  min-inline-size: 0;
}
.darkroom-stage {
  display: flex;
  align-items: safe center;
  justify-content: safe center;
  min-block-size: 0;
  min-inline-size: 0;
  padding: var(--fsus-space-4);
  overflow: auto;
  overscroll-behavior: contain;
  background: var(--fsus-color-fill-base);
}
.darkroom-desktop-row {
  display: flex;
  align-items: stretch;
  gap: var(--fsus-space-2);
}
.darkroom-ruler {
  position: relative;
  inline-size: 52px;
  flex: 0 0 auto;
  user-select: none;
}
.darkroom-ruler__track {
  position: relative;
  inline-size: 100%;
  block-size: 100%;
  border: 1px solid var(--fsus-border);
  border-radius: var(--fsus-radius-control);
  background: var(--fsus-paper);
  cursor: crosshair;
}
.darkroom-ruler__segment {
  position: absolute;
  inset-inline: 2px;
  display: grid;
  place-items: center;
  border: 0;
  border-radius: 3px;
  background: transparent;
  color: var(--fsus-color-text-muted);
  font-size: 10px;
  font-family: var(--fsus-typography-family-monospace);
  cursor: pointer;
}
.darkroom-ruler__segment:hover {
  background: var(--fsus-state-hover-bg);
}
.darkroom-ruler__segment.is-selected {
  background: var(--fsus-state-selected-bg);
  color: var(--fsus-scholarly-blue);
  font-weight: 600;
}
.darkroom-ruler__segment.is-empty {
  background-image: repeating-linear-gradient(
    -45deg,
    transparent,
    transparent 4px,
    color-mix(in srgb, var(--fsus-border) 60%, transparent) 4px,
    color-mix(in srgb, var(--fsus-border) 60%, transparent) 6px
  );
}
.darkroom-ruler__handle {
  position: absolute;
  inset-inline: -4px;
  z-index: 2;
  display: flex;
  align-items: center;
  justify-content: center;
  block-size: 18px;
  transform: translateY(-50%);
  padding: 0;
  border: 1px solid var(--fsus-scholarly-blue);
  border-radius: 999px;
  background: var(--fsus-paper);
  color: var(--fsus-scholarly-blue);
  cursor: ns-resize;
  touch-action: none;
}
.darkroom-ruler__handle.is-selected,
.darkroom-ruler__handle.is-dragging {
  background: var(--fsus-scholarly-blue);
  color: var(--fsus-paper);
}
.darkroom-ruler__badge {
  font-size: 10px;
  line-height: 1;
  font-variant-numeric: tabular-nums;
  font-family: var(--fsus-typography-family-monospace);
}
.darkroom-desktop-frame-shell {
  position: relative;
  overflow: hidden;
  border: 1px solid var(--fsus-border);
  border-radius: var(--fsus-radius-control);
  flex: 0 0 auto;
}
.darkroom-desktop-canvas {
  position: relative;
  inline-size: 1600px;
  block-size: 1000px;
  transform-origin: top left;
  background: var(--fsus-page);
  color: var(--fsus-ink);
  overflow: hidden;
}
.darkroom-desktop-canvas[data-ink-boost="1"][data-fsus-theme="light"] {
  --fsusblog-backdrop-ceiling: 0.42;
}
.darkroom-desktop-canvas[data-ink-boost="1"][data-fsus-theme="dark"] {
  --fsusblog-backdrop-ceiling: 0.36;
}
.darkroom-desktop-canvas[data-ink-boost="1"] :deep(.article-backdrop__svg path),
.darkroom-desktop-canvas[data-ink-boost="1"] .article-backdrop__svg path {
  stroke-width: 1.55;
}
.darkroom-sculpt-toolbar {
  display: flex;
  flex-direction: column;
  align-items: stretch;
  gap: 6px;
  padding: 6px;
  border: 1px solid var(--fsus-border);
  border-radius: var(--fsus-radius-panel);
  background: var(--fsus-paper);
  flex: 0 0 auto;
  align-self: flex-start;
  user-select: none;
}
.darkroom-sculpt-toolbar__group {
  display: flex;
  flex-direction: column;
  gap: 4px;
}
.darkroom-sculpt-toolbar__sep {
  display: block;
  block-size: 0;
  border-block-start: 1px solid var(--fsus-color-border-lighter);
  margin-block: 2px;
}
.darkroom-tool-btn {
  display: flex;
  flex-direction: column;
  align-items: center;
  justify-content: center;
  gap: 3px;
  min-inline-size: 52px;
  min-block-size: 46px;
  padding: 5px 4px;
  border: 1px solid transparent;
  border-radius: var(--fsus-radius-control);
  background: transparent;
  color: var(--fsus-color-text-muted);
  cursor: pointer;
}
@media (hover: hover) {
  .darkroom-tool-btn:hover:not([aria-disabled="true"]) {
    background: var(--fsus-state-hover-bg);
    color: var(--fsus-ink);
  }
}
.darkroom-tool-btn[aria-pressed="true"] {
  border-color: var(--fsus-scholarly-blue);
  background: var(--fsus-state-selected-bg);
  color: var(--fsus-scholarly-blue);
  font-weight: 600;
}
.darkroom-tool-btn[aria-disabled="true"] {
  opacity: 0.38;
  cursor: not-allowed;
}
.darkroom-tool-btn:focus-visible,
.darkroom-choice-btn:focus-visible,
.darkroom-inspector input[type="range"]:focus-visible {
  outline: 2px solid var(--fsus-scholarly-blue);
  outline-offset: 2px;
}
.darkroom-tool-btn__icon {
  inline-size: 18px;
  block-size: 18px;
  flex-shrink: 0;
}
.darkroom-tool-btn__label {
  font-size: 10px;
  line-height: 1.1;
  white-space: nowrap;
}
.darkroom-sculpt-overlay {
  position: absolute;
  inset: 0;
  z-index: 3;
  inline-size: 100%;
  block-size: 100%;
  touch-action: none;
  shape-rendering: geometricPrecision;
  cursor: crosshair;
}
.darkroom-sculpt-overlay.is-line-tool {
  cursor: crosshair;
}
.darkroom-sculpt-reticle {
  fill: color-mix(in srgb, var(--fsus-scholarly-blue) 5%, transparent);
  stroke: var(--fsus-scholarly-blue);
  stroke-opacity: 0.72;
  stroke-width: 1.8;
  pointer-events: none;
}
.darkroom-sculpt-reticle.is-void {
  stroke: var(--fsus-status-danger);
  stroke-dasharray: 6 5;
  fill: color-mix(in srgb, var(--fsus-status-danger) 5%, transparent);
}
.darkroom-sculpt-reticle--mirror {
  fill: none;
  stroke-opacity: 0.38;
  stroke-dasharray: 6 6;
}
.darkroom-sculpt-cutline {
  stroke: var(--fsus-scholarly-blue);
  stroke-width: 2.2;
  stroke-dasharray: 8 5;
  pointer-events: none;
}
.darkroom-sculpt-cutline.is-slice {
  stroke: var(--fsus-status-danger);
}
.darkroom-sculpt-cutline--mirror {
  stroke-opacity: 0.45;
  stroke-dasharray: 5 6;
}
.darkroom-sculpt-shiftvec {
  stroke: var(--fsus-scholarly-blue);
  stroke-width: 1.8;
  pointer-events: none;
}
.darkroom-sculpt-shiftvec.is-slice {
  stroke: var(--fsus-status-danger);
}
.darkroom-sculpt-cutdot {
  fill: var(--fsus-paper);
  stroke: var(--fsus-scholarly-blue);
  stroke-width: 2;
  pointer-events: none;
}
.darkroom-cropper-head__right {
  display: flex;
  align-items: center;
  gap: var(--fsus-space-2);
}
.darkroom-choice-btn--glyph {
  display: inline-flex;
  align-items: center;
  justify-content: center;
  gap: 5px;
}
.darkroom-skeleton-glyph {
  inline-size: 16px;
  block-size: 14px;
  flex-shrink: 0;
}
.darkroom-stroke-badge {
  font-size: 11px;
  font-variant-numeric: tabular-nums;
  color: var(--fsus-color-text-muted);
}
.darkroom-choice-grid {
  display: grid;
  grid-template-columns: repeat(2, minmax(0, 1fr));
  gap: 6px;
}
.darkroom-choice-row {
  display: grid;
  grid-template-columns: repeat(4, minmax(0, 1fr));
  gap: 4px;
}
.darkroom-choice-btn {
  min-block-size: 30px;
  padding: 4px 6px;
  border: 1px solid var(--fsus-border);
  border-radius: var(--fsus-radius-control);
  background: var(--fsus-page);
  color: var(--fsus-color-text-muted);
  font-size: 11px;
  line-height: 1.2;
  cursor: pointer;
  white-space: nowrap;
  overflow: hidden;
  text-overflow: ellipsis;
}
@media (hover: hover) {
  .darkroom-choice-btn:hover {
    background: var(--fsus-state-hover-bg);
    color: var(--fsus-ink);
  }
}
.darkroom-choice-btn[aria-pressed="true"] {
  border-color: var(--fsus-scholarly-blue);
  background: var(--fsus-state-selected-bg);
  color: var(--fsus-scholarly-blue);
  font-weight: 600;
}
.darkroom-inspector input[type="range"] {
  accent-color: var(--fsus-scholarly-blue);
  cursor: pointer;
}
@media (pointer: coarse) {
  .darkroom-tool-btn {
    min-inline-size: 56px;
    min-block-size: 48px;
  }
  .darkroom-choice-btn {
    min-block-size: 38px;
  }
}
@media (forced-colors: active) {
  .darkroom-tool-btn[aria-pressed="true"],
  .darkroom-choice-btn[aria-pressed="true"] {
    border-color: Highlight;
    color: Highlight;
  }
}
.darkroom-sim-header {
  position: relative;
  z-index: 2;
  block-size: 93px;
  border-block-end: 1px solid var(--fsus-color-border-lighter);
  background: var(--fsus-paper);
}
.darkroom-sim-header__bar {
  display: flex;
  align-items: center;
  inline-size: min(100%, 64rem);
  block-size: 100%;
  margin-inline: auto;
  padding-inline: 24px;
}
.darkroom-sim-header__brand {
  font-size: 24px;
  font-weight: 700;
  color: var(--fsus-color-text-primary);
}
.darkroom-desktop-scroll {
  position: relative;
  z-index: 1;
  block-size: calc(1000px - 93px);
  overflow: hidden;
}
.darkroom-guide-overlay {
  position: absolute;
  inset: 0;
  z-index: 3;
  inline-size: 100%;
  block-size: 100%;
  pointer-events: auto;
}
.darkroom-guide-overlay.is-freehand {
  cursor: crosshair;
}
.darkroom-guide-col {
  stroke: var(--fsus-scholarly-blue);
  stroke-opacity: 0.25;
  stroke-width: 1.5;
  stroke-dasharray: 6 6;
}
.darkroom-guide-feather {
  stroke: var(--fsus-ink);
  stroke-opacity: 0.14;
  stroke-width: 1;
  stroke-dasharray: 4 6;
}
.darkroom-guide-breakpoint {
  stroke: var(--fsus-scholarly-blue);
  stroke-opacity: 0.45;
  stroke-width: 1.5;
  stroke-dasharray: 5 5;
}
.darkroom-guide-spine {
  fill: none;
  stroke: var(--fsus-scholarly-blue);
  stroke-opacity: 0.5;
  stroke-width: 2;
  stroke-dasharray: 8 5;
}
.darkroom-guide-freehand {
  fill: none;
  stroke: var(--fsus-scholarly-blue);
  stroke-width: 2.5;
}
.darkroom-anchor-group {
  cursor: grab;
}
.darkroom-anchor-hit {
  fill: transparent;
}
.darkroom-anchor-dot {
  fill: var(--fsus-paper);
  stroke: var(--fsus-scholarly-blue);
  stroke-width: 2.5;
}
.darkroom-anchor-dot.is-dragging {
  fill: var(--fsus-scholarly-blue);
}
.darkroom-anchor-label {
  fill: var(--fsus-scholarly-blue);
  font-size: 13px;
  font-family: var(--fsus-typography-family-monospace);
  user-select: none;
  pointer-events: none;
}

/* Mobile stage */
.darkroom-mobile-row {
  display: flex;
  flex-wrap: wrap;
  align-items: flex-start;
  justify-content: center;
  gap: var(--fsus-space-4);
  inline-size: 100%;
}
.darkroom-cropper-card {
  display: grid;
  gap: var(--fsus-space-2);
  flex: 1 1 360px;
  max-inline-size: 460px;
  padding: var(--fsus-space-3);
  border: 1px solid var(--fsus-border);
  border-radius: var(--fsus-radius-panel);
  background: var(--fsus-paper);
}
.darkroom-cropper-head {
  display: flex;
  align-items: center;
  justify-content: space-between;
  gap: var(--fsus-space-2);
}
.darkroom-cropper-head h3 {
  margin: 0;
  font-size: var(--fsus-typography-body-md-size);
  font-weight: 600;
}
.darkroom-cropper-coords {
  font-family: var(--fsus-typography-family-monospace);
  font-size: var(--fsus-typography-caption-sm-size);
  color: var(--fsus-color-text-muted);
}
.darkroom-cropper-hint {
  margin: 0;
  font-size: var(--fsus-typography-caption-sm-size);
  color: var(--fsus-color-text-muted);
}
.darkroom-cropper-canvas {
  border: 1px solid var(--fsus-border);
  border-radius: var(--fsus-radius-control);
  background: var(--fsus-page);
  overflow: hidden;
}
.darkroom-cropper-svg {
  display: block;
  inline-size: 100%;
  aspect-ratio: 16 / 10;
  touch-action: none;
  shape-rendering: geometricPrecision;
}
.darkroom-cropper-wave {
  color: var(--fsus-ink);
  opacity: 0.36;
}
.darkroom-cropper-wave[data-tone="academic-blue"] {
  color: var(--fsus-scholarly-blue);
}
.darkroom-cropper-wave path {
  fill: none;
  stroke: currentColor;
  stroke-width: 1.5;
  vector-effect: non-scaling-stroke;
}
.darkroom-crop-rect {
  fill: color-mix(in srgb, var(--fsus-scholarly-blue) 12%, transparent);
  stroke: var(--fsus-scholarly-blue);
  stroke-width: 3;
  cursor: move;
}
.darkroom-crop-corner {
  fill: var(--fsus-paper);
  stroke: var(--fsus-scholarly-blue);
  stroke-width: 3;
  cursor: nwse-resize;
}
.darkroom-phone-frame {
  --fsusblog-header-height: 85px;
  --fsusblog-page-gutter: 16px;
  position: relative;
  inline-size: 390px;
  block-size: min(720px, calc(100dvh - 110px));
  border: 1px solid var(--fsus-border);
  border-radius: var(--fsus-radius-panel);
  background: var(--fsus-page);
  color: var(--fsus-ink);
  overflow-y: auto;
  overscroll-behavior: contain;
  flex: 0 0 auto;
}
.darkroom-phone-header {
  position: sticky;
  inset-block-start: 0;
  z-index: 10;
  display: flex;
  align-items: center;
  block-size: 85px;
  padding-inline: 16px;
  border-block-end: 1px solid var(--fsus-color-border-lighter);
  background: var(--fsus-paper);
}
.darkroom-phone-header__brand {
  font-size: 20px;
  font-weight: 700;
  color: var(--fsus-color-text-primary);
}
.darkroom-phone-body {
  display: block;
}
.darkroom-phone-article {
  padding-block-start: 2rem;
}

/* Right inspector */
.darkroom-inspector {
  display: flex;
  flex-direction: column;
  gap: var(--fsus-space-3);
  padding: var(--fsus-space-3);
  border-inline-start: 1px solid var(--fsus-border);
  background: var(--fsus-paper);
  overflow-y: auto;
  overscroll-behavior: contain;
  min-block-size: 0;
}
.darkroom-empty {
  display: grid;
  gap: var(--fsus-space-3);
  padding: var(--fsus-space-3);
  border: 1px dashed var(--fsus-border);
  border-radius: var(--fsus-radius-control);
}
.darkroom-empty__hint,
.darkroom-note {
  margin: 0;
  font-size: var(--fsus-typography-caption-md-size);
  line-height: 1.55;
  color: var(--fsus-color-text-muted);
}
.darkroom-error-box {
  display: grid;
  gap: var(--fsus-space-1);
  padding: var(--fsus-space-2) var(--fsus-space-3);
  border: 1px solid var(--fsus-status-danger);
  border-radius: var(--fsus-radius-control);
  background: color-mix(in srgb, var(--fsus-status-danger) 8%, var(--fsus-paper));
  color: var(--fsus-status-danger);
  font-size: var(--fsus-typography-caption-sm-size);
}
.darkroom-error-box__head {
  display: flex;
  flex-wrap: wrap;
  gap: var(--fsus-space-2);
  font-family: var(--fsus-typography-family-monospace);
}
.darkroom-error-box__msg {
  margin: 0;
  line-height: 1.45;
  color: var(--fsus-ink);
}
.darkroom-stats-row {
  display: flex;
  flex-wrap: wrap;
  gap: var(--fsus-space-2);
  font-size: var(--fsus-typography-caption-sm-size);
  font-family: var(--fsus-typography-family-monospace);
  color: var(--fsus-color-text-muted);
}
.darkroom-panel {
  display: grid;
  gap: var(--fsus-space-2);
  padding-block-start: var(--fsus-space-3);
  border-block-start: 1px solid var(--fsus-color-border-lighter);
}
.darkroom-panel__head {
  display: flex;
  flex-wrap: wrap;
  align-items: center;
  justify-content: space-between;
  gap: var(--fsus-space-2);
}
.darkroom-panel__head h4 {
  margin: 0;
  font-size: var(--fsus-typography-caption-md-size);
  font-weight: 600;
}
.darkroom-panel__actions,
.darkroom-group-tabs,
.darkroom-pill-row,
.darkroom-spine-actions {
  display: flex;
  flex-wrap: wrap;
  align-items: center;
  gap: var(--fsus-space-1);
}
.darkroom-two-col {
  display: grid;
  grid-template-columns: 96px minmax(0, 1fr);
  gap: var(--fsus-space-2);
  align-items: end;
}
.darkroom-field,
.darkroom-field-row {
  display: grid;
  gap: 4px;
  min-inline-size: 0;
}
.darkroom-label {
  display: flex;
  align-items: center;
  justify-content: space-between;
  gap: var(--fsus-space-2);
  font-size: var(--fsus-typography-caption-sm-size);
  font-weight: 500;
  color: var(--fsus-color-text-muted);
}
.darkroom-value {
  font-family: var(--fsus-typography-family-monospace);
  color: var(--fsus-ink);
}
.darkroom-input {
  inline-size: 100%;
  min-block-size: 32px;
  padding: 4px 8px;
  border: 1px solid var(--fsus-border);
  border-radius: var(--fsus-radius-control);
  background: var(--fsus-page);
  color: var(--fsus-ink);
  font-size: var(--fsus-typography-caption-md-size);
}
.darkroom-input:focus-visible,
.darkroom-json-textarea:focus-visible {
  outline: 2px solid var(--fsus-scholarly-blue);
  outline-offset: 1px;
}
.darkroom-input--mono,
.darkroom-json-textarea {
  font-family: var(--fsus-typography-family-monospace);
}
.darkroom-json-textarea {
  inline-size: 100%;
  padding: var(--fsus-space-2);
  border: 1px solid var(--fsus-border);
  border-radius: var(--fsus-radius-control);
  background: var(--fsus-page);
  color: var(--fsus-ink);
  font-size: 11px;
  line-height: 1.45;
  resize: vertical;
}
.darkroom-field-error {
  margin: 0;
  font-size: var(--fsus-typography-caption-sm-size);
  color: var(--fsus-status-danger);
}
.darkroom-pill {
  padding: 3px 8px;
  border: 1px solid var(--fsus-border);
  border-radius: var(--fsus-radius-control);
  background: var(--fsus-page);
  color: var(--fsus-color-text-muted);
  font-size: 11px;
  font-family: var(--fsus-typography-family-monospace);
  cursor: pointer;
}
.darkroom-pill.is-active {
  border-color: var(--fsus-scholarly-blue);
  background: var(--fsus-state-selected-bg);
  color: var(--fsus-scholarly-blue);
  font-weight: 600;
}
.darkroom-pill.is-empty {
  border-style: dashed;
}
.darkroom-checkbox {
  display: inline-flex;
  align-items: center;
  gap: var(--fsus-space-2);
  font-size: var(--fsus-typography-caption-md-size);
  color: var(--fsus-ink);
  cursor: pointer;
}
.darkroom-vars-hint {
  margin: 0;
  font-size: 11px;
  line-height: 1.5;
  color: var(--fsus-color-text-muted);
  overflow-wrap: anywhere;
}

@media (max-width: 1023px) {
  .darkroom-workspace {
    grid-template-columns: minmax(0, 1fr);
    grid-template-rows: minmax(260px, 1fr) minmax(260px, 1fr);
  }
  .darkroom-inspector {
    border-inline-start: 0;
    border-block-start: 1px solid var(--fsus-border);
  }
}
</style>
