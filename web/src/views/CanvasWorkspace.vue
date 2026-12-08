<script setup lang="ts">
import type { HTMLAttributes, InputHTMLAttributes } from 'vue'
import { computed, nextTick, onMounted, onScopeDispose, ref, shallowRef, watch } from 'vue'
import { onBeforeRouteLeave, onBeforeRouteUpdate, RouterLink, useRoute, useRouter } from 'vue-router'
import type { ThemeMode } from '@ozwasyd/fsusui/theme'
import {
  FsusAlert, FsusButton, FsusDialog, FsusEmptyState, FsusInlineActions, FsusInput,
  FsusPageHeader, FsusResourceList, FsusResourceListItem, FsusSegmentedControl,
  FsusSelect, FsusSkeleton, FsusTag, type FsusSegmentOption,
} from '@ozwasyd/fsusui'
import { api } from '../../contracts/client'
import { canvasGraph, defaultCanvasViewport, type CanvasGraphEdge, type CanvasGraphHeader, type CanvasNode } from '../../contracts/canvas-graph'
import { confirmCanvasLink, previewCanvasLink } from '../../contracts/canvas-links'
import { canvasBundle } from '../../contracts/canvas-bundle'
import AccountWorkspace from '../AccountWorkspace.vue'
import SiteAuthLayout from '../SiteAuthLayout.vue'
import SiteHeaderPreferences from '../SiteHeaderPreferences.vue'
import { adminWorkspaceNavGroups } from '../adminWorkspaceRoutes'
import { t } from '../siteLocale'
import { cancelCanvasEditorHandoff, canvasEditorHandoffKey, offerCanvasEditorHandoff } from '../authoring/canvasEditorHandoff'
import {
  filterEndpointChoices, filterMemberChoices, filterOutlineEdges, filterOutlineNodes, hasNextOutlinePage,
  resolveHistoryShortcutAction, sliceOutlineRecords, type CanvasNotice,
} from '../authoring/canvasCommands'
import { CanvasController, type CanvasFormFields, type CanvasIdentity } from '../authoring/canvasController'
import CanvasBoard from '../authoring/CanvasBoard.vue'
import CanvasBundlePanel from '../authoring/CanvasBundlePanel.vue'
import { credentialEpoch, currentAuthorSession as currentSession, identityEpoch, invalidateSession, refreshSession, signOut } from '../session'
import { consumeAuthoringSessionPreload, readInitialCanvasDocuments } from '../workspacePreload'

withDefaults(defineProps<{ themeMode?: ThemeMode }>(), { themeMode: 'system' })
const emit = defineEmits<{ theme: [mode: ThemeMode] }>()

const route = useRoute(), router = useRouter()
const documentId = computed(() => typeof route.params.id === 'string' ? route.params.id.toLowerCase() : '')
const preloadedAuth = consumeAuthoringSessionPreload(), initialCanvasDocuments = readInitialCanvasDocuments()
const ready = ref(preloadedAuth), tools = ref<HTMLElement>(), graph = ref<HTMLElement>()
const loggingOut = ref(false)
const ownerLife = new AbortController()

const navGroups = computed(() => adminWorkspaceNavGroups.map(group => ({
  label: t(group.label),
  links: group.links.map(({ path, label }) => ({ to: path, label: t(label) })),
})))

async function logOut() {
  if (loggingOut.value) return
  loggingOut.value = true
  try {
    await signOut(ownerLife.signal)
    if (!ownerLife.signal.aborted) await router.replace('/login')
  } catch {
    if (!ownerLife.signal.aborted) invalidateSession()
  } finally {
    if (!ownerLife.signal.aborted) loggingOut.value = false
  }
}

function currentIdentity(): CanvasIdentity | null {
  const session = currentSession.value
  return session ? { name: session.name, generation: session.generation, canAuthor: session.canAuthor, expiresAt: session.expiresAt, siteSessionId: session.siteSessionId, credentialEpoch: credentialEpoch.value } : null
}

const controller = new CanvasController({
  transport: {
    list: signal => canvasGraph.list(signal),
    page: (id, position, signal) => canvasGraph.page(id, position, signal),
    history: (id, expectedRevision, signal) => canvasGraph.history(id, expectedRevision, signal),
    write: (command, signal) => canvasGraph.write(command, signal),
    resolveReference: (id, nodeId, revision, signal, session) => canvasGraph.resolve(id, nodeId, revision, signal, session),
    readDraft: (articleId, signal) => api.draft(articleId, signal),
    readPublicArticle: (articleId, signal) => api.publicArticle(articleId, signal),
    previewLink: (input, host, target, signal, visualOnly) => previewCanvasLink(input, host, target, signal, visualOnly),
    confirmLink: (preview, signal) => confirmCanvasLink(preview, signal),
  },
  navigation: {
    openDocument: id => router.push({ name: 'canvas-document', params: { id } }),
    openCanvasList: () => router.replace({ name: 'canvas' }),
    openEditor: async (articleId, token) => !(await router.push({ name: 'edit', params: { id: articleId }, state: { [canvasEditorHandoffKey]: token } })),
  },
  handoff: { offer: offerCanvasEditorHandoff, cancel: cancelCanvasEditorHandoff },
  onInvalidateSession: () => invalidateSession(),
  nativeMarkdownAvailable: Boolean(import.meta.env.FSUS_MARKDOWN_NATIVE),
})

const state = shallowRef(controller.state)
const pendingDelete = shallowRef<{ document: CanvasGraphHeader; revision: bigint; token: number }>()
const unsubscribe = controller.subscribe(() => { state.value = controller.state })

watch(state, () => {
  const pending = pendingDelete.value
  if (pending && (!state.value.authorized || controller.contextToken !== pending.token ||
    state.value.document !== pending.document || state.value.document.revision !== pending.revision))
    pendingDelete.value = undefined
}, { flush: 'sync' })

watch([documentId, identityEpoch, currentSession, ready], () => {
  controller.syncContext({ documentId: documentId.value, identity: currentIdentity(), identityEpoch: identityEpoch.value, ready: ready.value, initialDocuments: initialCanvasDocuments })
}, { immediate: true, flush: 'sync' })

const formatNotice = (notice: CanvasNotice | undefined) => notice ? (notice.kind === 'text' ? notice.text : t(notice.key)) : ''
const message = computed(() => formatNotice(state.value.message))
const error = computed(() => formatNotice(state.value.error))
const referenceOpenNotice = computed(() => formatNotice(state.value.referenceOpenNotice))
const outlineSearch = computed({ get: () => state.value.outlineSearch, set: value => controller.setOutlineSearch(value) })
const field = <K extends keyof CanvasFormFields>(key: K) => computed({
  get: () => state.value[key],
  set: (value: CanvasFormFields[K]) => controller.updateForm({ [key]: value } as Partial<CanvasFormFields>),
})
const title = field('title'), nodeKind = field('nodeKind'), note = field('note'), article = field('article'), anchor = field('anchor')
const pinned = field('pinned'), endpoint = field('endpoint'), choiceFilter = field('choiceFilter'), edgeKind = field('edgeKind'), label = field('label')

const formActions = {
  title: { save: () => controller.saveTitle(), label: 'author.canvas.save_canvas', ready: () => !!title.value.trim() },
  node: { save: () => controller.saveNode(), label: 'author.canvas.save_node', ready: () => true },
  edge: { save: () => controller.saveEdge(), label: 'author.canvas.save_edge', ready: () => !!endpoint.value },
} as const
const formAction = computed(() => state.value.form && formActions[state.value.form])
const formLocked = computed(() => state.value.working || !!state.value.retry)
const linkLocked = computed(() => state.value.linkPending || state.value.linkUnconfirmed)
const isReferenceKind = computed(() =>
  nodeKind.value === 'article-reference' || nodeKind.value === 'heading-reference' || nodeKind.value === 'block-reference')

const nodeTypeLabels = computed(() => ({
  'plain-text-note': t('author.canvas.note'), 'article-reference': t('page.article'),
  'heading-reference': t('author.canvas.heading'), 'block-reference': t('author.canvas.block'), 'group-frame': t('author.canvas.frame'),
}))
const nodeLabel = (node: CanvasNode) =>
  'text' in node ? node.text.slice(0, 70) : t('author.canvas.kind_reference_article', { kind: nodeTypeLabels.value[node.kind], article: node.articleId })
function edgeLabel(edge: CanvasGraphEdge) {
  const from = state.value.byId.get(edge.sourceNodeId), to = state.value.byId.get(edge.targetNodeId)
  return edge.label || `${from ? nodeLabel(from) : t('author.canvas.unloaded_node')} → ${to ? nodeLabel(to) : t('author.canvas.unloaded_node')}`
}

const viewOptions = computed<FsusSegmentOption[]>(() => [
  { value: 'canvas', label: t('page.canvas-document') },
  { value: 'outline', label: t('author.canvas.outline') },
])
const referenceKindOptions = computed(() => [
  { value: 'article-reference', label: t('page.article') },
  { value: 'heading-reference', label: t('author.canvas.heading') },
  { value: 'block-reference', label: t('author.canvas.block') },
])
const edgeKindOptions = computed(() => [
  { value: 'visual-only', label: t('author.canvas.visual_connection') },
  { value: 'explicit-reference-note', label: t('author.canvas.explicit_reference') },
])

const outlineQuery = computed(() => state.value.view === 'outline' ? state.value.outlineSearch.trim().toLowerCase() : '')
const matchingNodes = computed(() => state.value.view === 'outline' ? filterOutlineNodes(state.value.nodes, state.value.outlineSearch, nodeLabel) : [])
const matchingEdges = computed(() => state.value.view === 'outline' ? filterOutlineEdges(state.value.edges, state.value.outlineSearch, edgeLabel) : [])
const outlineNodes = computed(() => state.value.view === 'outline' ? sliceOutlineRecords(matchingNodes.value, state.value.outlinePage) : [])
const outlineEdges = computed(() => state.value.view === 'outline' ? sliceOutlineRecords(matchingEdges.value, state.value.outlinePage) : [])
const hasNextOutline = computed(() => state.value.view === 'outline' && hasNextOutlinePage(matchingNodes.value.length, matchingEdges.value.length, state.value.outlinePage))
const memberChoices = computed(() => filterMemberChoices(state.value.nodes, choiceFilter.value, nodeLabel))
const memberSelectOptions = computed(() => memberChoices.value.map(node => ({ value: node.id, label: nodeLabel(node) })))
const endpointChoices = computed(() => filterEndpointChoices(state.value.nodes, state.value.byId, endpoint.value, choiceFilter.value, nodeLabel))
const endpointSelectOptions = computed(() => [
  ...(state.value.editingEdge && !state.value.byId.has(state.value.editingEdge.targetNodeId)
    ? [{ value: state.value.editingEdge.targetNodeId, label: t('author.canvas.current_target') }]
    : []),
  ...endpointChoices.value.map(node => ({ value: node.id, label: nodeLabel(node) })),
])

const referenceStatus = computed(() => ({
  unavailable: t('author.canvas.this_reference_is_unavailable'), resolved: t('author.canvas.reference_resolved'),
  'missing-anchor': t('author.canvas.the_anchor_does_not_exist_at_this_revision'),
  'duplicate-anchor': t('author.canvas.the_anchor_is_ambiguous_at_this_revision'),
  'stale-revision': t('author.canvas.the_referenced_revision_is_unavailable'),
}))

const protectUnload = (event: BeforeUnloadEvent) => { if (controller.shouldProtectUnload) event.preventDefault() }
onMounted(() => {
  window.addEventListener('beforeunload', protectUnload)
  if (!preloadedAuth) void refreshSession(ownerLife.signal)
    .finally(() => { if (!ownerLife.signal.aborted) ready.value = true })
    .catch(() => { controller.setSessionVerificationError() })
})
onScopeDispose(() => { unsubscribe(); ownerLife.abort(); controller.dispose(); window.removeEventListener('beforeunload', protectUnload) })
const canNavigate = () => controller.canNavigate
onBeforeRouteUpdate(canNavigate)
onBeforeRouteLeave(canNavigate)

const openImported = (id: string) => { void router.push({ name: 'canvas-document', params: { id } }) }
function onMembersChange(value: unknown) {
  const selected = Array.isArray(value) ? value.map(String) : []
  controller.setFrameMembers(memberChoices.value, selected)
}

function deleteDocument() {
  const selected = state.value.document
  if (!selected || state.value.disabled || !controller.isAuthorized() || ownerLife.signal.aborted) return
  pendingDelete.value = { document: selected, revision: selected.revision, token: controller.contextToken }
}

async function confirmDeleteDocument() {
  const pending = pendingDelete.value
  pendingDelete.value = undefined
  if (!pending || ownerLife.signal.aborted || controller.contextToken !== pending.token ||
    !controller.isAuthorized() || state.value.disabled || state.value.document !== pending.document ||
    state.value.document.revision !== pending.revision) return
  await controller.deleteDocument(pending.document)
}

async function travel(action: 'undo' | 'redo') {
  const current = state.value.document
  if (!current || !state.value.historyActionAvailable[action]) return
  const token = controller.contextToken
  const trigger = tools.value?.querySelector<HTMLButtonElement>(`button.canvas-${action}`)
  const hadFocus = trigger === window.document.activeElement
  await controller.travel(action)
  await nextTick()
  if (!hadFocus || ownerLife.signal.aborted || controller.contextToken !== token || !controller.isAuthorized() || state.value.document?.id !== current.id) return
  const active = window.document.activeElement
  if (active !== trigger && active !== window.document.body) return
  if (trigger && !trigger.disabled) trigger.focus()
  else graph.value?.querySelector<HTMLElement>('.canvas-board, .canvas-outline')?.focus({ preventScroll: true })
}

function historyShortcut(event: KeyboardEvent) {
  const action = resolveHistoryShortcutAction(event)
  if (!action || !state.value.historyActionAvailable[action] || !(event.target instanceof HTMLElement) ||
    !graph.value?.contains(event.target) || event.target.closest('input, textarea, select, [contenteditable]:not([contenteditable="false"])')) return
  event.preventDefault()
  void travel(action)
}

const nativeInputAttrs = {
  outlineSearch: { id: 'canvas-outline-search' },
  name: { id: 'canvas-name', maxlength: 128 },
  nodeTextNote: { id: 'canvas-node-text', maxlength: 8192 },
  nodeTextFrame: { id: 'canvas-node-text', maxlength: 128 },
  filterMembers: { id: 'canvas-filter-members' },
  article: { id: 'canvas-article', inputmode: 'numeric' },
  anchor: { id: 'canvas-anchor', maxlength: 64 },
  pin: { id: 'canvas-pin', inputmode: 'numeric' },
  filterEndpoint: { id: 'canvas-filter-endpoint' },
  edgeLabel: { id: 'canvas-edge-label', maxlength: 128 },
} satisfies Record<string, InputHTMLAttributes>
</script>

<template>
  <div class="canvas-root">
    <template v-if="!documentId">
      <SiteAuthLayout v-if="ready && !state.authorized" :theme-mode="themeMode" @theme="emit('theme', $event)">
        <main class="canvas-auth-gate" tabindex="-1">
          <FsusPageHeader :title="t('author.canvas.canvases')" />
          <FsusEmptyState :title="t('author.canvas.log_in_to_access_canvas')">
            <RouterLink class="canvas-login-link" :to="{ name: 'login', query: { redirect: route.fullPath } }">
              {{ t('page.login') }}
            </RouterLink>
          </FsusEmptyState>
        </main>
      </SiteAuthLayout>
      <AccountWorkspace
        v-else
        home="/"
        :label="t('admin.menu')"
        :groups="navGroups"
        surface="task"
        :theme-mode="themeMode"
        @theme="emit('theme', $event)"
      >
        <template #actions="{ drawer }">
          <FsusButton :variant="drawer ? 'default' : 'ghost'" :loading="loggingOut" @click="logOut">{{ t('admin.logout') }}</FsusButton>
        </template>
        <main class="canvas-list-page" tabindex="-1">
          <FsusPageHeader
            :title="t('author.canvas.canvases')"
            v-bind="({ 'data-fsus-density': 'compact' }) as HTMLAttributes"
          >
            <template v-if="state.authorized && ready" #actions>
              <FsusInlineActions v-bind="({ 'data-fsus-density': 'compact' }) as HTMLAttributes">
                <CanvasBundlePanel :key="identityEpoch" :disabled="state.disabled" @imported="openImported" @pending="controller.setBundlePending($event)" @expired="invalidateSession()" />
                <FsusButton variant="primary" :disabled="state.disabled" @click="controller.openTitleForm()">{{ t('author.canvas.new_canvas') }}</FsusButton>
              </FsusInlineActions>
            </template>
          </FsusPageHeader>

          <FsusSkeleton v-if="!ready || state.loading" :rows="4" animated />
          <template v-else>
            <FsusAlert v-if="error" tone="danger" :title="error" :closable="false" show-icon />
            <p v-if="message" class="canvas-status" role="status">{{ message }}</p>
            <FsusInlineActions v-if="state.stale || state.retry || state.graphReadFailure" v-bind="({ 'data-fsus-density': 'compact' }) as HTMLAttributes">
              <FsusButton v-if="state.stale || state.graphReadFailure" :disabled="state.loading" @click="controller.load()">{{ t('author.canvas.reload_canvas') }}</FsusButton>
              <FsusButton v-if="state.retry" :disabled="state.working" @click="controller.send(state.retry)">{{ t('author.canvas.retry_change') }}</FsusButton>
            </FsusInlineActions>
            <section :aria-label="t('author.canvas.canvas_documents')">
              <FsusEmptyState v-if="!state.documents.length" :title="t('author.canvas.no_canvases_yet')" />
              <FsusResourceList v-else class="canvas-doc-list" v-bind="({ 'data-fsus-density': 'compact' }) as HTMLAttributes">
                <FsusResourceListItem v-for="item in state.documents" :key="item.id">
                  <div class="canvas-doc-row">
                    <RouterLink class="canvas-doc-link" :to="{ name: 'canvas-document', params: { id: item.id } }">{{ item.title }}</RouterLink>
                    <FsusTag size="sm" tone="neutral">{{ t('author.canvas.nodes_nodes_edges_edges', { nodes: item.nodeCount, edges: item.edgeCount }) }}</FsusTag>
                  </div>
                </FsusResourceListItem>
              </FsusResourceList>
            </section>
          </template>
        </main>
      </AccountWorkspace>
    </template>

    <div v-else class="canvas-studio" @keydown="historyShortcut">
      <header class="canvas-studio-topbar">
        <div class="canvas-studio-topbar__left">
          <RouterLink class="canvas-studio-back" to="/admin/canvas" :aria-label="t('author.canvas.all_canvases')">
            <span aria-hidden="true">←</span>
            <span class="canvas-studio-back__label">{{ t('author.canvas.all_canvases') }}</span>
          </RouterLink>
          <span class="canvas-studio-divider" aria-hidden="true" />
          <h1 id="canvas-title" class="canvas-studio-heading">{{ state.document?.title ?? t('page.canvas-document') }}</h1>
        </div>
        <div class="canvas-studio-topbar__right">
          <SiteHeaderPreferences :theme-mode="themeMode" @theme="emit('theme', $event)" />
        </div>
      </header>

      <main class="canvas-studio-main" aria-labelledby="canvas-title" tabindex="-1">
        <p v-if="!ready" class="canvas-status" role="status">{{ t('author.canvas.verifying_author_session') }}</p>
        <FsusEmptyState v-else-if="!state.authorized" :title="t('author.canvas.log_in_to_access_canvas')">
          <RouterLink class="canvas-login-link" :to="{ name: 'login', query: { redirect: route.fullPath } }">{{ t('page.login') }}</RouterLink>
        </FsusEmptyState>
        <template v-else>
          <FsusAlert v-if="error" tone="danger" :title="error" :closable="false" show-icon />
          <p v-if="message" class="canvas-status" role="status">{{ message }}</p>
          <FsusSkeleton v-if="state.loading && !state.document" :rows="4" animated />
          <FsusInlineActions v-if="state.stale || state.retry || state.graphReadFailure" v-bind="({ 'data-fsus-density': 'compact' }) as HTMLAttributes">
            <FsusButton v-if="state.stale || state.graphReadFailure" :disabled="state.loading" @click="controller.load()">{{ t('author.canvas.reload_canvas') }}</FsusButton>
            <FsusButton v-if="state.retry" :disabled="state.working" @click="controller.send(state.retry)">{{ t('author.canvas.retry_change') }}</FsusButton>
          </FsusInlineActions>

          <section v-if="state.document" class="canvas-document-section" :aria-label="t('author.canvas.canvas_document')">
            <div ref="tools" class="canvas-toolbar" role="group" :aria-label="t('author.canvas.canvas_tools')">
              <FsusButton class="canvas-undo" native-type="button" size="sm" :disabled="!state.historyActionAvailable.undo" @click="travel('undo')">{{ t('author.canvas.undo') }}</FsusButton>
              <FsusButton class="canvas-redo" native-type="button" size="sm" :disabled="!state.historyActionAvailable.redo" @click="travel('redo')">{{ t('author.canvas.redo') }}</FsusButton>
              <FsusButton v-if="state.historyFailure" native-type="button" size="sm" :disabled="state.disabled || state.historyLoading" @click="controller.loadHistory()">{{ t('author.canvas.retry_canvas_history') }}</FsusButton>
              <FsusButton native-type="button" size="sm" :disabled="state.disabled" @click="controller.openNodeForm('plain-text-note')">{{ t('author.canvas.add_note') }}</FsusButton>
              <FsusButton native-type="button" size="sm" :disabled="state.disabled" @click="controller.openNodeForm('article-reference')">{{ t('author.canvas.add_reference') }}</FsusButton>
              <FsusButton native-type="button" size="sm" :disabled="state.disabled" @click="controller.openNodeForm('group-frame')">{{ t('author.canvas.add_frame') }}</FsusButton>
              <FsusButton native-type="button" size="sm" :disabled="state.disabled || !state.selectedNode" @click="controller.openEdgeForm()">{{ t('author.canvas.connect') }}</FsusButton>
              <FsusButton native-type="button" size="sm" variant="ghost" :disabled="state.disabled" @click="controller.zoom(-250)">{{ t('author.canvas.zoom_out') }}</FsusButton>
              <FsusButton native-type="button" size="sm" variant="ghost" :disabled="state.disabled" @click="controller.zoom(250)">{{ t('author.canvas.zoom_in') }}</FsusButton>
              <FsusButton native-type="button" size="sm" variant="ghost" :disabled="state.disabled" @click="controller.saveViewport(defaultCanvasViewport)">{{ t('author.canvas.reset_view') }}</FsusButton>
              <div class="canvas-view-switch">
                <FsusSegmentedControl
                  :model-value="state.view"
                  :options="viewOptions"
                  v-bind="({ 'aria-label': t('author.canvas.outline') }) as HTMLAttributes"
                  @update:model-value="v => controller.setView(v === 'outline' ? 'outline' : 'canvas')"
                />
              </div>
            </div>

            <div ref="graph" class="canvas-graph">
              <CanvasBoard v-if="state.view === 'canvas'" :nodes="state.nodes" :edges="state.edges" :nodes-by-id="state.byId" :viewport="state.document.viewport"
                :selected-node-id="state.nodeId" :selected-edge-id="state.edgeId" :focus-request-id="state.focusBoardNode" :disabled="state.disabled"
                @focus-request-handled="controller.clearFocusRequest()"
                @select-node="controller.chooseNode($event)" @select-edge="controller.chooseEdge($event)"
                @move-node="(id, geometry) => controller.moveNode(id, geometry)" @viewport="controller.saveViewport($event)" />
              <section v-else class="canvas-outline" :aria-label="t('author.canvas.canvas_outline')" tabindex="-1">
                <div class="canvas-field">
                  <label for="canvas-outline-search">{{ t('author.canvas.find_loaded_records') }}</label>
                  <FsusInput
                    type="search"
                    clearable
                    :model-value="outlineSearch"
                    v-bind="nativeInputAttrs.outlineSearch"
                    @update:model-value="v => outlineSearch = String(v)"
                  />
                </div>
                <h2>{{ t('author.canvas.nodes') }}</h2>
                <p v-if="!matchingNodes.length" class="canvas-status">{{ outlineQuery ? t('author.canvas.no_matching_loaded_nodes') : t('author.canvas.no_nodes_in_this_canvas') }}</p>
                <ul v-else class="canvas-outline-list">
                  <li v-for="node in outlineNodes" :key="node.id">
                    <FsusButton
                      native-type="button"
                      size="sm"
                      block
                      :variant="state.nodeId === node.id ? 'primary' : 'ghost'"
                      class="canvas-outline-btn"
                      v-bind="({ 'aria-pressed': state.nodeId === node.id }) as HTMLAttributes"
                      @click="controller.chooseNode(node.id)"
                    >{{ nodeLabel(node) }}</FsusButton>
                  </li>
                </ul>
                <h2>{{ t('author.canvas.edges') }}</h2>
                <p v-if="!matchingEdges.length" class="canvas-status">{{ outlineQuery ? t('author.canvas.no_matching_loaded_edges') : t('author.canvas.no_loaded_edges') }}</p>
                <ul v-else class="canvas-outline-list">
                  <li v-for="edge in outlineEdges" :key="edge.id">
                    <FsusButton
                      native-type="button"
                      size="sm"
                      block
                      :variant="state.edgeId === edge.id ? 'primary' : 'ghost'"
                      class="canvas-outline-btn"
                      v-bind="({ 'aria-pressed': state.edgeId === edge.id }) as HTMLAttributes"
                      @click="controller.chooseEdge(edge.id)"
                    >{{ edgeLabel(edge) }}</FsusButton>
                  </li>
                </ul>
                <FsusInlineActions v-bind="({ role: 'group', 'aria-label': t('author.canvas.outline_pages') }) as HTMLAttributes">
                  <FsusButton size="sm" :disabled="state.outlinePage === 0" @click="controller.previousOutlinePage()">{{ t('author.canvas.previous_outline_page') }}</FsusButton>
                  <FsusButton size="sm" :disabled="!hasNextOutline" @click="controller.nextOutlinePage()">{{ t('author.canvas.next_outline_page') }}</FsusButton>
                </FsusInlineActions>
              </section>

              <aside class="canvas-selection" :aria-label="t('author.canvas.selected_canvas_record')">
                <template v-if="state.selectedNode">
                  <h2>{{ nodeTypeLabels[state.selectedNode.kind] }}</h2>
                  <p v-if="'text' in state.selectedNode" class="canvas-selection-body">{{ state.selectedNode.text }}</p>
                  <p v-else class="canvas-selection-body">{{ t('author.canvas.article_article', { article: state.selectedNode.articleId }) }}<template v-if="state.selectedNode.pinnedRevision">{{ t('author.canvas.revision_revision', { revision: String(state.selectedNode.pinnedRevision) }) }}</template></p>
                  <p v-if="'anchor' in state.selectedNode" class="canvas-status">{{ t('author.canvas.anchor_anchor', { anchor: state.selectedNode.anchor }) }}</p>
                  <p v-if="state.selectedNode.kind === 'group-frame'" class="canvas-status">{{ t(state.selectedNode.memberIds.length === 1 ? 'author.canvas.count_member' : 'author.canvas.count_members', { count: state.selectedNode.memberIds.length }) }}</p>
                  <div v-if="state.selectedReference" class="canvas-reference-preview" role="region" :aria-label="t('author.canvas.canvas_reference_preview')">
                    <FsusButton native-type="button" size="sm" :disabled="state.disabled || state.referenceLoading" @click="controller.resolveReference()">{{ t('author.canvas.resolve_reference') }}</FsusButton>
                    <p v-if="state.referenceLoading" class="canvas-status" role="status">{{ t('author.canvas.resolving_reference') }}</p>
                    <FsusAlert v-if="state.referenceError" tone="danger" :title="t('author.canvas.could_not_resolve_the_reference_try_again')" :closable="false" />
                    <template v-if="state.reference">
                      <p class="canvas-status" role="status">{{ referenceStatus[state.reference.state] }}</p>
                      <template v-if="state.reference.articleRevision !== null">
                        <h3 v-if="state.reference.title">{{ state.reference.title }}</h3>
                        <p class="canvas-status">{{ state.reference.pinned ? t('author.canvas.pinned_revision') : t('author.canvas.resolved_revision') }} {{ state.reference.articleRevision }}</p>
                        <p v-if="state.reference.state === 'resolved' && state.reference.excerpt" class="canvas-reference-excerpt">{{ state.reference.excerpt }}</p>
                        <FsusButton v-if="state.canOpenReference" native-type="button" size="sm" :disabled="state.disabled || state.referenceLoading" @click="controller.openReference()">{{ t('author.canvas.open_in_editor') }}</FsusButton>
                        <p v-if="referenceOpenNotice" class="canvas-status" role="status">{{ referenceOpenNotice }}</p>
                      </template>
                    </template>
                  </div>
                  <FsusInlineActions v-bind="({ 'data-fsus-density': 'compact' }) as HTMLAttributes">
                    <FsusButton v-if="state.view === 'outline'" size="sm" :disabled="state.disabled" @click="controller.showNode()">{{ t('author.canvas.show_on_canvas') }}</FsusButton>
                    <FsusButton size="sm" :disabled="state.disabled" @click="controller.openNodeForm(state.selectedNode.kind, true)">{{ t('author.canvas.edit_node') }}</FsusButton>
                    <FsusButton size="sm" variant="ghost" tone="danger" :disabled="state.disabled" @click="controller.patch([{ kind: 'remove-node', id: state.selectedNode.id }])">{{ t('author.canvas.remove_node') }}</FsusButton>
                  </FsusInlineActions>
                </template>
                <template v-else-if="state.selectedEdge">
                  <h2>{{ state.selectedEdge.kind === 'visual-only' ? t('author.canvas.visual_connection') : t('author.canvas.explicit_reference') }}</h2>
                  <p class="canvas-selection-body">{{ edgeLabel(state.selectedEdge) }}</p>
                  <FsusInlineActions v-bind="({ 'data-fsus-density': 'compact' }) as HTMLAttributes">
                    <FsusButton v-if="state.activeLink" size="sm" :disabled="state.disabled" @click="controller.prepareLink()">
                      {{ state.selectedEdge.kind === 'visual-only' ? t('author.canvas.review_visual_connection') : t('author.canvas.review_article_link') }}
                    </FsusButton>
                    <FsusButton size="sm" :disabled="state.disabled" @click="controller.openEdgeForm(state.selectedEdge)">{{ t('author.canvas.edit_edge') }}</FsusButton>
                    <FsusButton size="sm" variant="ghost" tone="danger" :disabled="state.disabled" @click="controller.patch([{ kind: 'remove-edge', id: state.selectedEdge.id }])">{{ t('author.canvas.remove_edge') }}</FsusButton>
                  </FsusInlineActions>
                </template>
                <template v-else>
                  <h2>{{ t('author.canvas.selection') }}</h2>
                  <p class="canvas-status">{{ t('author.canvas.select_a_node_or_edge') }}</p>
                </template>
              </aside>
            </div>

            <footer class="canvas-footer">
              <span class="canvas-footer-meta">{{ t('author.canvas.revision_revision_nodes_nodecount_nodes_edges_edgecount_edges', { revision: String(state.document.revision), nodes: state.nodes.length, nodeCount: state.document.nodeCount, edges: state.edges.length, edgeCount: state.document.edgeCount }) }}</span>
              <p v-if="state.loadingAll" class="canvas-status" role="status">{{ t('author.canvas.loading_progress_of_total_records', { progress: state.bulkProgress, total: state.document.nodeCount + state.document.edgeCount }) }}</p>
              <FsusInlineActions v-bind="({ 'data-fsus-density': 'compact' }) as HTMLAttributes">
                <FsusButton v-if="state.offset !== null" size="sm" :disabled="state.disabled" @click="controller.load(true)">{{ t('author.canvas.load_more_records') }}</FsusButton>
                <FsusButton v-if="state.offset !== null" size="sm" :disabled="state.disabled" @click="controller.loadAll()">{{ t('author.canvas.load_all_records') }}</FsusButton>
                <FsusButton size="sm" :disabled="state.disabled" @click="controller.openTitleForm()">{{ t('author.canvas.rename_canvas') }}</FsusButton>
                <a
                  v-if="!state.disabled"
                  :href="canvasBundle.downloadHref(state.document.id, state.document.revision)"
                  download="canvas.fsuscanvas"
                  class="canvas-bundle-export"
                  :title="t('author.canvas.download_revision_revision_notes_are_unencrypted', { revision: String(state.document.revision) })"
                >{{ t('author.canvas.export_canvas_bundle') }}</a>
                <FsusButton size="sm" variant="ghost" tone="danger" :disabled="state.disabled" @click="deleteDocument">{{ t('author.canvas.delete_canvas') }}</FsusButton>
              </FsusInlineActions>
            </footer>
          </section>
        </template>
      </main>
    </div>

    <FsusDialog v-if="state.authorized" :open="!!pendingDelete" :title="t('author.canvas.delete_canvas')"
      width="min(28rem, calc(100vw - 2rem))"
      @update:open="open => { if (!open) pendingDelete = undefined }">
      <p class="canvas-dialog-copy">{{ t('author.canvas.delete_this_canvas_and_its_nodes_and_edges') }}</p>
      <template #footer>
        <FsusInlineActions>
          <FsusButton variant="ghost" @click="pendingDelete = undefined">{{ t('nav.cancel') }}</FsusButton>
          <FsusButton variant="danger" :disabled="state.disabled" @click="confirmDeleteDocument">{{ t('account.message94') }}</FsusButton>
        </FsusInlineActions>
      </template>
    </FsusDialog>

    <FsusDialog v-if="state.authorized" :open="!!state.form" :title="state.form === 'title' ? (state.document ? t('author.canvas.rename_canvas') : t('author.canvas.new_canvas')) :
      state.form === 'node' ? (state.editingNode ? t('author.canvas.edit_node') : t('author.canvas.add_node')) : (state.editingEdge ? t('author.canvas.edit_edge') : t('author.canvas.connect_nodes'))"
      width="min(32rem, calc(100vw - 2rem))"
      :close-on-click-backdrop="!formLocked" :close-on-escape="!formLocked"
      :show-close="!formLocked" @update:open="open => { if (!open && !formLocked) controller.closeForm() }">
      <form v-if="formAction" :key="state.form" id="canvas-record-form" class="canvas-form" @submit.prevent="formAction.save()">
        <FsusAlert v-if="state.form && error" tone="danger" :title="error" :closable="false" show-icon />
        <template v-if="state.form === 'title'">
          <div class="canvas-field">
            <label for="canvas-name">{{ t('author.canvas.canvas_title') }}</label>
            <FsusInput :model-value="title" :disabled="formLocked" v-bind="nativeInputAttrs.name" @update:model-value="v => title = String(v)" />
          </div>
        </template>
        <template v-else-if="state.form === 'node'">
          <div v-if="isReferenceKind" class="canvas-field">
            <label for="canvas-reference">{{ t('author.canvas.reference_type') }}</label>
            <FsusSelect
              :model-value="nodeKind"
              :options="referenceKindOptions"
              :disabled="!!state.editingNode || formLocked"
              v-bind="({ id: 'canvas-reference', 'aria-label': t('author.canvas.reference_type') }) as HTMLAttributes"
              @update:model-value="v => { if (v === 'article-reference' || v === 'heading-reference' || v === 'block-reference') nodeKind = v }"
            />
          </div>
          <template v-if="nodeKind === 'plain-text-note' || nodeKind === 'group-frame'">
            <div class="canvas-field">
              <label for="canvas-node-text">{{ nodeKind === 'group-frame' ? t('author.canvas.frame_name') : t('author.canvas.note_text') }}</label>
              <FsusInput
                type="textarea"
                :rows="4"
                :model-value="note"
                :disabled="formLocked"
                v-bind="nodeKind === 'group-frame' ? nativeInputAttrs.nodeTextFrame : nativeInputAttrs.nodeTextNote"
                @update:model-value="v => note = String(v)"
              />
            </div>
            <template v-if="nodeKind === 'group-frame'">
              <div class="canvas-field">
                <label for="canvas-filter-members">{{ t('author.canvas.filter_loaded_frame_members') }}</label>
                <FsusInput :model-value="choiceFilter" :disabled="formLocked" v-bind="nativeInputAttrs.filterMembers" @update:model-value="v => choiceFilter = String(v)" />
              </div>
              <div class="canvas-field">
                <label for="canvas-members">{{ t('author.canvas.loaded_frame_members') }}</label>
                <FsusSelect
                  multiple
                  :model-value="[...state.members]"
                  :options="memberSelectOptions"
                  :disabled="formLocked"
                  v-bind="({ id: 'canvas-members', 'aria-label': t('author.canvas.loaded_frame_members') }) as HTMLAttributes"
                  @update:model-value="onMembersChange"
                />
                <p class="canvas-status">{{ t('author.canvas.count_selected', { count: state.members.length }) }}</p>
              </div>
            </template>
          </template>
          <template v-else>
            <div class="canvas-field">
              <label for="canvas-article">{{ t('admin.moderation.m35') }}</label>
              <FsusInput :model-value="article" :disabled="formLocked" v-bind="nativeInputAttrs.article" @update:model-value="v => article = String(v)" />
            </div>
            <div v-if="nodeKind !== 'article-reference'" class="canvas-field">
              <label for="canvas-anchor">{{ t('author.canvas.anchor_id') }}</label>
              <FsusInput :model-value="anchor" :disabled="formLocked" v-bind="nativeInputAttrs.anchor" @update:model-value="v => anchor = String(v)" />
            </div>
            <div class="canvas-field">
              <label for="canvas-pin">{{ t('author.canvas.pinned_revision_optional') }}</label>
              <FsusInput :model-value="pinned" :disabled="formLocked" v-bind="nativeInputAttrs.pin" @update:model-value="v => pinned = String(v)" />
            </div>
          </template>
        </template>
        <template v-else-if="state.form === 'edge'">
          <div class="canvas-field">
            <label for="canvas-filter-endpoint">{{ t('author.canvas.filter_loaded_nodes') }}</label>
            <FsusInput :model-value="choiceFilter" :disabled="formLocked" v-bind="nativeInputAttrs.filterEndpoint" @update:model-value="v => choiceFilter = String(v)" />
          </div>
          <div class="canvas-field">
            <label for="canvas-endpoint">{{ t('author.canvas.target_node') }}</label>
            <FsusSelect
              :model-value="endpoint"
              :options="endpointSelectOptions"
              :placeholder="t('author.canvas.choose_a_loaded_node')"
              :disabled="formLocked"
              v-bind="({ id: 'canvas-endpoint', 'aria-label': t('author.canvas.target_node') }) as HTMLAttributes"
              @update:model-value="v => endpoint = String(v ?? '')"
            />
          </div>
          <div class="canvas-field">
            <label for="canvas-edge-kind">{{ t('author.canvas.edge_type') }}</label>
            <FsusSelect
              :model-value="edgeKind"
              :options="edgeKindOptions"
              :disabled="formLocked"
              v-bind="({ id: 'canvas-edge-kind', 'aria-label': t('author.canvas.edge_type') }) as HTMLAttributes"
              @update:model-value="v => edgeKind = v === 'explicit-reference-note' ? 'explicit-reference-note' : 'visual-only'"
            />
          </div>
          <div class="canvas-field">
            <label for="canvas-edge-label">{{ t('author.canvas.edge_label_optional') }}</label>
            <FsusInput :model-value="label" :disabled="formLocked" v-bind="nativeInputAttrs.edgeLabel" @update:model-value="v => label = String(v)" />
          </div>
        </template>
      </form>
      <template #footer>
        <FsusInlineActions>
          <FsusButton v-if="state.retry" :disabled="state.working" @click="controller.send(state.retry)">{{ t('author.canvas.retry_change') }}</FsusButton>
          <FsusButton v-else-if="state.form" variant="ghost" :disabled="state.working" @click="controller.closeForm()">{{ t('nav.cancel') }}</FsusButton>
          <FsusButton v-if="formAction" class="canvas-form-submit" native-type="submit" v-bind="{ form: 'canvas-record-form' }" variant="primary" :disabled="formLocked || !formAction.ready()">{{ t(formAction.label) }}</FsusButton>
        </FsusInlineActions>
      </template>
    </FsusDialog>

    <FsusDialog v-if="state.authorized" :open="!!state.plan" :title="t('author.canvas.review_article_link')" :show-close="!linkLocked"
      width="min(36rem, calc(100vw - 2rem))"
      :close-on-escape="!linkLocked" :close-on-click-backdrop="!linkLocked" @update:open="open => { if (!open && !linkLocked) controller.cancelLink() }">
      <div v-if="state.plan" class="canvas-link-dialog">
        <p class="canvas-dialog-copy">{{ t('author.canvas.add_this_markdown_to_the_end_of_article_article_s_private_draft', { article: state.plan.hostArticleId }) }}</p>
        <p v-if="state.plan.edgeKind === 'visual-only'" class="canvas-status">{{ t('author.canvas.use_the_selected_visual_connection_as_an_article_link_the_connection_stays_in_the_canvas') }}</p>
        <pre class="canvas-link-preview">{{ state.plan.insertedMarkdown }}</pre>
        <FsusAlert v-if="error" tone="danger" :title="error" :closable="false" show-icon />
      </div>
      <template #footer>
        <FsusInlineActions>
          <FsusButton variant="ghost" :disabled="linkLocked" @click="controller.cancelLink()">{{ t('nav.cancel') }}</FsusButton>
          <FsusButton variant="primary" :disabled="state.linkPending" @click="controller.applyLink()">{{ state.linkUnconfirmed ? t('author.canvas.retry_confirmation') : t('author.canvas.confirm_link') }}</FsusButton>
        </FsusInlineActions>
      </template>
    </FsusDialog>
  </div>
</template>

<style scoped lang="scss">
@use '../admin-surface' as surface;

.canvas-root { min-inline-size: 0; }
.canvas-auth-gate, .canvas-list-page { display: grid; gap: var(--fsus-space-5); min-inline-size: 0; }
.canvas-login-link {
  display: inline-flex;
  align-items: center;
  justify-content: center;
  min-block-size: var(--fsus-control-height);
  padding-inline: var(--fsus-space-4);
  border-radius: var(--fsus-radius-control);
  background: var(--fsus-ink);
  color: var(--fsus-paper);
  font-size: var(--fsus-typography-body-md-size);
  font-weight: var(--fsus-typography-weight-medium);
  text-decoration: none;
  transition: background-color var(--fsus-motion-control) var(--fsus-motion-standard);
}
.canvas-login-link:hover { background: var(--fsus-color-action-primary); color: var(--fsus-primitive-color-white); }
.canvas-login-link:focus-visible { outline: 2px solid var(--fsus-color-action-primary); outline-offset: 2px; }

.canvas-doc-row { display: flex; flex-wrap: wrap; align-items: center; justify-content: space-between; gap: var(--fsus-space-3); inline-size: 100%; }
.canvas-doc-link { color: var(--fsus-color-text-primary); font-size: var(--fsus-typography-body-md-size); font-weight: var(--fsus-typography-weight-medium); text-decoration: none; overflow-wrap: anywhere; }
.canvas-doc-link:hover { color: var(--fsus-color-action-primary); text-decoration: underline; }
.canvas-doc-link:focus-visible { outline: 2px solid var(--fsus-color-action-primary); outline-offset: 2px; border-radius: var(--fsus-radius-control-small); }

.canvas-studio { display: grid; grid-template-columns: minmax(0, 1fr); grid-template-rows: auto minmax(0, 1fr); inline-size: 100%; min-block-size: 100dvh; overflow-x: clip; background: var(--fsus-page); }
.canvas-studio-topbar { display: flex; flex-wrap: nowrap; align-items: center; justify-content: space-between; gap: var(--fsus-space-3); min-inline-size: 0; min-block-size: var(--fsus-menu-horizontal-height, 60px); padding-inline: var(--fsus-space-4); border-block-end: 1px solid var(--fsus-border); background: var(--fsus-paper); }
.canvas-studio-topbar__left, .canvas-studio-topbar__right { display: flex; flex-wrap: nowrap; align-items: center; gap: var(--fsus-space-2); min-inline-size: 0; }
.canvas-studio-topbar__right { flex: 0 1 auto; }
.canvas-studio-back { display: inline-flex; align-items: center; gap: var(--fsus-space-1); min-block-size: var(--fsus-control-height-action); padding-inline: var(--fsus-space-2); border-radius: var(--fsus-radius-control); color: var(--fsus-color-text-muted); font-size: var(--fsus-typography-body-md-size); font-weight: var(--fsus-typography-weight-medium); text-decoration: none; white-space: nowrap; flex-shrink: 0; transition: color var(--fsus-motion-control-fast) var(--fsus-motion-standard), background-color var(--fsus-motion-control-fast) var(--fsus-motion-standard); }
.canvas-studio-back:hover { color: var(--fsus-ink); background: var(--fsus-color-fill-light); }
.canvas-studio-back:focus-visible { outline: 2px solid var(--fsus-color-action-primary); outline-offset: 2px; }
.canvas-studio-divider { inline-size: 1px; block-size: 1rem; background: var(--fsus-border); flex: 0 0 auto; }
.canvas-studio-heading { margin: 0; font-size: var(--fsus-typography-body-md-size); font-weight: var(--fsus-typography-weight-medium); color: var(--fsus-ink); white-space: nowrap; overflow: hidden; text-overflow: ellipsis; }
.canvas-bundle-export { @include surface.action-link; }

.canvas-studio-main { inline-size: min(82rem, 100%); margin-inline: auto; padding: var(--fsus-space-5) var(--fsus-space-4) var(--fsus-space-8); display: grid; align-content: start; gap: var(--fsus-space-4); min-inline-size: 0; }
.canvas-document-section { display: grid; gap: var(--fsus-space-4); min-inline-size: 0; }
.canvas-toolbar { display: flex; flex-wrap: wrap; align-items: center; gap: var(--fsus-space-2); }
.canvas-view-switch { margin-inline-start: auto; max-inline-size: 100%; overflow-x: auto; white-space: nowrap; }
.canvas-graph { display: grid; grid-template-columns: minmax(0, 1fr) 18rem; gap: var(--fsus-space-4); align-items: start; }
.canvas-selection, .canvas-outline { @include surface.data-region; overflow-wrap: anywhere; }
.canvas-selection h2, .canvas-outline h2 { @include surface.group-title; }
.canvas-selection-body, .canvas-dialog-copy { margin: 0; white-space: pre-wrap; font-size: var(--fsus-typography-body-md-size); line-height: 1.55; color: var(--fsus-color-text-primary); }
.canvas-status { margin: 0; font-size: var(--fsus-typography-caption-md-size); color: var(--fsus-color-text-quiet); line-height: 1.5; }
.canvas-reference-preview { display: grid; gap: var(--fsus-space-2); padding-block-start: var(--fsus-space-3); border-block-start: 1px solid var(--fsus-color-border-lighter); }
.canvas-reference-preview h3 { @include surface.group-title; }
.canvas-reference-excerpt { margin: 0; border-inline-start: 2px solid var(--fsus-color-border-subtle); padding-inline-start: var(--fsus-space-3); font-size: var(--fsus-typography-caption-md-size); color: var(--fsus-color-text-muted); }
.canvas-outline-list { list-style: none; margin: 0; padding: 0; display: grid; gap: var(--fsus-space-1); }
.canvas-outline-btn { justify-content: flex-start; text-align: start; }
.canvas-form, .canvas-link-dialog { display: grid; gap: var(--fsus-space-3); }
.canvas-field { @include surface.field-stack; }
.canvas-field label { @include surface.field-label; }
.canvas-link-preview { margin: 0; white-space: pre-wrap; overflow-wrap: anywhere; padding: var(--fsus-space-3); border: 1px solid var(--fsus-color-border-lighter); border-radius: var(--fsus-radius-control); background: var(--fsus-color-surface-raised); font-family: var(--fsus-typography-family-monospace, ui-monospace, monospace); font-size: var(--fsus-typography-caption-md-size); }
.canvas-footer { display: flex; flex-wrap: wrap; align-items: center; justify-content: space-between; gap: var(--fsus-space-3); padding-block-start: var(--fsus-space-3); border-block-start: 1px solid var(--fsus-color-border-lighter); }
.canvas-footer-meta { font-size: var(--fsus-typography-caption-md-size); color: var(--fsus-color-text-quiet); font-variant-numeric: tabular-nums; }

@media (max-width: 767px) {
  .canvas-studio-topbar { gap: var(--fsus-space-2); min-block-size: 56px; padding-inline: var(--fsus-space-2); }
  .canvas-studio-topbar__left { flex: 1 1 auto; }
  .canvas-studio-back { min-inline-size: var(--fsus-control-height); min-block-size: var(--fsus-control-height); justify-content: center; padding-inline: var(--fsus-space-1); }
  .canvas-studio-back__label, .canvas-studio-divider { position: absolute; inline-size: 1px; block-size: 1px; margin: -1px; padding: 0; overflow: hidden; clip-path: inset(50%); white-space: nowrap; }
  .canvas-studio-topbar__right { flex: 0 0 auto; }
  .canvas-studio-main { padding: var(--fsus-space-4) var(--fsus-space-3) var(--fsus-space-6); }
  .canvas-view-switch { margin-inline-start: 0; }
  .canvas-graph { grid-template-columns: minmax(0, 1fr); }
}

@media (prefers-reduced-motion: reduce) {
  .canvas-login-link, .canvas-studio-back { transition-duration: 1ms; }
}
</style>
