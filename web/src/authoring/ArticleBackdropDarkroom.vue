<script setup lang="ts">
import { computed, nextTick, onBeforeUnmount, onMounted, ref, shallowRef, watch } from 'vue'
import { FsusAlert, FsusButton, FsusSegmentedControl, FsusTag, type FsusSegmentOption } from '@ozwasyd/fsusui'
import '@ozwasyd/fsusui/styles/markdown.css'
import { FsusMarkdownRenderer } from '@ozwasyd/fsusui/markdown'
import { decodeBackdropPack, type DecodedBackdropPack } from '../../contracts/article-backdrop'
import { draftBackdrop } from '../../contracts/article-backdrop-client'
import { articleMedia } from '../../contracts/article-media'
import { ApiError } from '../../contracts/client'
import { privateMediaHref } from '../../contracts/private-media'
import { WireLimits } from '../../contracts/wire.generated'
import ArticleBackdrop from '../components/ArticleBackdrop.vue'
import ArticleMarkdownScope from '../components/ArticleMarkdownScope.vue'
import { siteTitle } from '../siteBrand'
import { t } from '../siteLocale'
import { buildGuideSpine } from './backdrop/compiler'
import {
  BACKDROP_LOGICAL_HEIGHT,
  BACKDROP_LOGICAL_WIDTH,
  BACKDROP_MAX_ANCHORS,
  BACKDROP_MAX_BEAMS_PER_GROUP,
  BACKDROP_MAX_GROUPS,
  BACKDROP_MAX_SEGMENTS,
  cloneBackdropSource,
  createCleanStarterGroup,
  createCleanStarterSource,
  createDefaultAnchors,
  normalizeBackdropSource,
  type AnchorPoint,
  type BackdropCompileError,
  type BackdropCompileStats,
  type BackdropSource,
  type BeamGroup,
  type CoordFrame,
  type JoinMode,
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
const cropSvgEl = ref<SVGSVGElement>()
const rulerTrackEl = ref<HTMLElement>()

const previewTheme = ref<'light' | 'dark'>('light')
const previewDevice = ref<'desktop' | 'mobile'>('desktop')
const showGuides = ref(true)
const showJsonPanel = ref(false)
const freehandMode = ref(false)
const freehandStroke = ref<AnchorPoint[]>([])

const loading = ref(false)
const saving = ref(false)
const loadError = ref('')
const saveError = ref('')
const confirmDiscard = ref(false)
const dirty = ref(false)

const enabled = ref(false)
const source = ref<BackdropSource>(createCleanStarterSource())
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
  const ceiling = previewTheme.value === 'dark' ? 0.075 : 0.055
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
    const result = await ensureCompiler().compile(snapshot, BACKDROP_WORKER_TIMEOUT_MS)
    if (seq !== compileSeq) return
    compiling.value = false
    if (result.ok) {
      compiledPack.value = result.bakedPack
      compileStats.value = result.stats
      compileError.value = null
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

  if (props.articleId <= 0 || !props.credential) {
    enabled.value = false
    loadedCoverMediaId.value = null
    source.value = createCleanStarterSource()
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
        source.value = parsed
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
    source.value = createCleanStarterSource()
    syncJsonFromSource()
    scheduleCompile(true)
  } catch (reason) {
    if (signal.aborted) return
    if (reason instanceof ApiError && reason.status === 404) {
      enabled.value = false
      source.value = createCleanStarterSource()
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
    markDirtyAndCompile(true)
  } else {
    enabled.value = true
    if (source.value.groups.length === 0) source.value = createCleanStarterSource()
    markDirtyAndCompile(true)
  }
}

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
  const rect = rulerTrackEl.value.getBoundingClientRect()
  if (rect.height <= 0) return
  const tVal = (e.clientY - rect.top) / rect.height
  insertBreakpointAt(tVal)
}

function startBoundaryDrag(idx: number, e: PointerEvent) {
  e.stopPropagation()
  selectedBoundaryIdx.value = idx
  draggingBoundaryIdx.value = idx
  ;(e.currentTarget as HTMLElement).setPointerCapture(e.pointerId)
}

function moveBoundaryDrag(idx: number, e: PointerEvent) {
  if (draggingBoundaryIdx.value !== idx || !rulerTrackEl.value) return
  const rect = rulerTrackEl.value.getBoundingClientRect()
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
function svgPointFromEvent(svg: SVGSVGElement | undefined, e: PointerEvent | MouseEvent): AnchorPoint | null {
  if (!svg) return null
  const rect = svg.getBoundingClientRect()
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
  const pt = svgPointFromEvent(overlaySvgEl.value, e)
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
  const pt = svgPointFromEvent(cropSvgEl.value, e)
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
    source.value = normalized
    enabled.value = true
    activeGroupIdx.value = 0
    selectedSegmentIdx.value = 0
    selectedBoundaryIdx.value = 0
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
  updateDesktopScale()
})

watch(desktopHostEl, (el, prev) => {
  if (resizeObserver && prev) resizeObserver.unobserve(prev)
  if (resizeObserver && el) {
    resizeObserver.observe(el)
    updateDesktopScale()
  }
})

onBeforeUnmount(() => {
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
            v-if="enabled && previewDevice === 'desktop'"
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
          <!-- Desktop Preview + Vertical Piecewise Ruler -->
          <div v-if="previewDevice === 'desktop'" class="darkroom-desktop-row">
            <aside
              v-if="enabled"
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
                v-bind="{ 'data-fsus-theme': previewTheme, 'data-testid': 'backdrop-desktop-preview' }"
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

                <ArticleBackdrop
                  v-if="enabled && compiledPack"
                  :pack="compiledPack"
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

                <!-- Interactive SVG Overlay for Spine, Anchors, Freehand & Alignment -->
                <svg
                  v-if="enabled && (showGuides || freehandMode)"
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
                <span class="darkroom-cropper-coords">
                  [{{ source.mobileViewBox.join(', ') }}]
                </span>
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
