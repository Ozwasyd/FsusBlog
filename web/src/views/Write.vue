<script setup lang="ts">
import { computed, defineAsyncComponent, nextTick, onBeforeUnmount, onMounted, ref, shallowRef, watch, type ComponentPublicInstance } from 'vue'
import { RouterLink, useRouter } from 'vue-router'
import {
  FsusAlert, FsusButton, FsusDialog, FsusDropdown, FsusDropdownItem, FsusDropdownMenu,
  FsusInput, FsusSettingsSection, FsusTag, FsusFormItem } from '@ozwasyd/fsusui'
import { t } from '../siteLocale'
import ArticleTaxonomy from './ArticleTaxonomy.vue'
import WorkspaceTabs from '../authoring/WorkspaceTabs.vue'
import WorkspaceSourcePane from '../authoring/WorkspaceSourcePane.vue'
import ArticleLibraryRail from '../authoring/ArticleLibraryRail.vue'
import ArticleQuickSwitcher from '../authoring/ArticleQuickSwitcher.vue'
import EditorInspector from '../authoring/EditorInspector.vue'
import ArticleCover from '../authoring/ArticleCover.vue'
import ArticleBackdropSection from '../authoring/ArticleBackdropSection.vue'
import ArticleSummary from '../authoring/ArticleSummary.vue'
import MarkdownExportControl from '../authoring/MarkdownExportControl.vue'
const ArticleBackdropDarkroom = defineAsyncComponent(() => import('../authoring/ArticleBackdropDarkroom.vue'))
const ArticleProperties = defineAsyncComponent(() => import('./ArticleProperties.vue'))
const AuthorPluginPreview = defineAsyncComponent(() => import('../authoring/AuthorPluginPreview.vue'))
const RevisionHistory = defineAsyncComponent(() => import('../authoring/RevisionHistory.vue'))
const ArticleSchedule = defineAsyncComponent(() => import('../authoring/ArticleSchedule.vue'))
const ArticleRights = defineAsyncComponent(() => import('../authoring/ArticleRights.vue'))
const ArticleMedia = defineAsyncComponent(() => import('../authoring/ArticleMedia.vue'))
const DocumentExportTasks = defineAsyncComponent(() => import('../authoring/DocumentExportTasks.vue'))
const DraftMarkdownImport = defineAsyncComponent(() => import('../authoring/DraftMarkdownImport.vue'))
import { useWorkspaceSplitLayout } from '../authoring/useWorkspaceSplitLayout'
import { useWriteWorkspace } from '../authoring/useWriteWorkspace'
import type { RecentlyClosed, WorkspaceGroup } from '../authoring/workspaceRegistry'

const router = useRouter()
const summaryEditor = shallowRef<InstanceType<typeof ArticleSummary>>()
const taxonomyEditor = shallowRef<InstanceType<typeof ArticleTaxonomy>>()
const libraryRail = ref<InstanceType<typeof ArticleLibraryRail>>()
const quickSwitcher = ref<InstanceType<typeof ArticleQuickSwitcher>>()
const leftDock = ref<HTMLElement>()
const rightDock = ref<HTMLElement>()
const outlineLauncherSlot = ref<HTMLElement>()
const moreTrigger = ref<ComponentPublicInstance & { ref?: HTMLButtonElement }>()
const dialogArticleInput = ref<InstanceType<typeof FsusInput>>()
const workspaceDialogOpen = ref(false)
const backdropDarkroomOpen = ref(false)
const backdropRefreshToken = ref(0)
let workspaceDialogFocus: (() => void) | undefined
let workspaceDialogGeneration = 0
const explicitTabStrip = ref(false)
const localInspectorOpen = ref(false)
const compactViewport = ref(false)
const paneRefs = new Map<number, InstanceType<typeof WorkspaceSourcePane>>()

let viewportMedia: MediaQueryList | undefined
const syncViewport = () => { compactViewport.value = viewportMedia?.matches ?? false }
onMounted(() => { viewportMedia = window.matchMedia('(max-width: 1023px)'); syncViewport(); viewportMedia.addEventListener('change', syncViewport) })
onBeforeUnmount(() => { viewportMedia?.removeEventListener('change', syncViewport) })
const exportFormats = [undefined, 'docx', 'html', 'epub', 'pdf'] as const

const {
  route, id, tabsControl, articleInput, reload, currentSession, identityEpoch, credentialEpoch,
  workspaceState, original, tab, workspaceTabs, workspaceRevision, sourcePanes, hasSecondaryGroup,
  recentlyClosed, inspectorOpen, persistentWorkspace, authorizationReady, loading, opening, closingTabs,
  recovery, recoveryItems, recoveryFailure, recoveryChecking, recoveryWorking, recoveryBlocked,
  notice, failure, navigationNotice, groupNotice, layoutNotice, supportsSavedGroups,
  recentOpensVersion, recentOpensNotice, openInput, openAddress, inputArticle, selectedPanelTitle,
  articleDirty, summaryDirty, summarySaving, metadataDirty, dirty, hasConflict, articlePending, pending, canSwitch,
  retry, validTitle, validBody, editable, cannotWrite, credential, publishedPath, canImportDraft, canChangeCover, canChangeBackdrop, canPreviewPlugin,
  canChangeSummary, summaryBlockReason, canArrangeGroups, otherGroup, activeGroupTabs, activeGroupIndex, canCloseGroupTabs,
  canPublish, canPublishImages, revisionComparisonActive, taxonomyModalActive, coverModalActive, backdropModalActive, sourceInspectorPending,
  sourceSeek, historicalSeek, propertySeek, summarySeek, finishSourceSeek, finishHistoricalSeek,
  closeHistoricalSeek, finishPropertySeek, recheckComparison, focusSource, focusGroup, reopenRecent,
  activateQuickResult, focusQuickResult, quickResultHref, openArticle, openSavedWorkspace, navigateTo,
  paneFocused, changeComposition, canMoveBackgroundTab, moveBackgroundTab, arrangeGroups,
  setInspectorOpen, togglePin, closeGroupTabs, closeTab, edit, loadImportedDraft, restoreDraft, submit,
  publishSelectedImages, saveCover, saveBackdrop, saveSummary, reloadDraft, setTaxonomyDirty, setSummaryDirty, markTaxonomyStale,
  setPropertyPending, setRevisionComparisonActive, setTaxonomyModalActive, setCoverModalActive, setBackdropModalActive,
} = useWriteWorkspace()

const {
  editorArea, splitter, selectedPanes, twoSources, minimumShare, primaryWidth, showComparison,
  splitColumns, primaryPane, resizePrimary, startResize, dragResize, endResize, keyboardResize,
} = useWorkspaceSplitLayout({ sourcePanes, activeTab: tab, editable, credential, identityEpoch, recheckComparison, focusSource })

function setPaneRef(sessionId: number, instance: unknown) {
  if (instance) paneRefs.set(sessionId, instance as InstanceType<typeof WorkspaceSourcePane>)
  else paneRefs.delete(sessionId)
}

const activePaneRef = computed(() => tab.value ? paneRefs.get(tab.value.sessionId) : undefined)
const activeSourceDraft = computed(() => {
  const sessionId = tab.value?.sessionId
  if (sessionId !== undefined) {
    const pane = sourcePanes.value.find(item => item.tab.sessionId === sessionId)
    if (pane) return pane.draft
  }
  return original.value ? { title: original.value.title, body: original.value.body } : { title: '', body: '' }
})
function openBackdropDarkroom() {
  backdropDarkroomOpen.value = true
  setBackdropModalActive(true)
}
function closeBackdropDarkroom() {
  backdropDarkroomOpen.value = false
  setBackdropModalActive(false)
}
function onBackdropSaved() {
  backdropRefreshToken.value++
}
const canOpenOutlineFromMenu = computed(() => Boolean(editable.value && activePaneRef.value?.hasNativeMarkdown && !activePaneRef.value.outlineDisabled))
const moreButtonElement = (): HTMLElement | null =>
  moreTrigger.value?.ref instanceof HTMLElement ? moreTrigger.value.ref : moreTrigger.value?.$el instanceof HTMLElement ? moreTrigger.value.$el : null
const onLibraryVisibility = (open: boolean) => { if (open) for (const pane of paneRefs.values()) pane.closeOutline(false) }
const onOutlineVisibility = (open: boolean) => { if (open) libraryRail.value?.close(false) }

const pageHeading = computed(() => id.value === undefined ? t('page.article-workspace') : id.value === 0 ? t('page.write') : t('page.edit'))
const statusTagType = computed<'danger' | 'warning' | 'success' | 'info'>(() =>
  hasConflict.value ? 'danger' : articleDirty.value ? 'warning' : original.value?.published ? 'success' : 'info')
const statusLabel = computed(() =>
  hasConflict.value ? t('author.write.saveConflict') : articleDirty.value ? t('author.write.unsaved') : original.value?.published ? t('admin.taxonomy.m15') : t('author.write.draft'))
const showTabStrip = computed(() => Boolean(authorizationReady.value && currentSession.value?.canAuthor &&
  (workspaceTabs.value.length >= 2 || hasSecondaryGroup.value || ((persistentWorkspace.value || explicitTabStrip.value) && workspaceTabs.value.length >= 1))))
const hasWorkspaceNotices = computed(() => Boolean(opening.value || groupNotice.value || navigationNotice.value || layoutNotice.value ||
  (hasSecondaryGroup.value && persistentWorkspace.value && !supportsSavedGroups.value) || recentOpensNotice.value))
const activeTabTitle = computed(() => tab.value?.title.trim() || t('author.workspaceTabs.untitled.article'))
const cannotPinActiveTab = computed(() => {
  const current = tab.value
  return !current || !canSwitch.value || current.risk === 'blocked' || (current.mode === 'pinned' && (current.articleId === 0 || current.risk !== 'clean'))
})

watch(identityEpoch, () => {
  workspaceDialogGeneration++
  workspaceDialogFocus = undefined
  workspaceDialogOpen.value = explicitTabStrip.value = localInspectorOpen.value = false
  closeBackdropDarkroom()
})
watch(id, (next, previous) => {
  if (next === undefined || (previous !== undefined && previous !== 0 && next !== previous)) {
    localInspectorOpen.value = false
    closeBackdropDarkroom()
  }
})
function onInspectorOpened(open: boolean) {
  localInspectorOpen.value = open
  setInspectorOpen(open)
}
watch(() => workspaceTabs.value.length, count => { if (count === 0) explicitTabStrip.value = false })

function togglePinFromDialog() {
  const current = tab.value
  if (!current) return
  if (current.mode !== 'pinned') explicitTabStrip.value = true
  togglePin(current)
}
function openWorkspaceDialog() {
  workspaceDialogGeneration++
  workspaceDialogFocus = undefined
  workspaceDialogOpen.value = true
}
function finishWorkspaceDialogClose() {
  const focus = workspaceDialogFocus
  workspaceDialogFocus = undefined
  if (!workspaceDialogOpen.value) focus?.()
}
function onWorkspaceDialogOpen() {
  const generation = workspaceDialogGeneration
  void nextTick(() => {
    if (workspaceDialogOpen.value && workspaceDialogGeneration === generation) dialogArticleInput.value?.focus()
  })
}
function onWorkspaceDialogClose() {
  const generation = workspaceDialogGeneration
  void nextTick(() => {
    if (!workspaceDialogOpen.value && workspaceDialogGeneration === generation) finishWorkspaceDialogClose()
  })
}
const submitOpenArticle = (splitGroup = false) => { if (inputArticle.value !== undefined) workspaceDialogOpen.value = false; openArticle(splitGroup) }
const runArrangeGroups = (destination?: WorkspaceGroup) => { workspaceDialogFocus = arrangeGroups(destination); workspaceDialogOpen.value = false }
const runEqualizeGroups = () => { resizePrimary(50) }

async function runCloseGroupTabs(event: MouseEvent, onlyRight: boolean) {
  const beforeCount = workspaceTabs.value.length, epoch = identityEpoch.value, sessionId = tab.value?.sessionId
  const current = () => epoch === identityEpoch.value && sessionId === tab.value?.sessionId
  await closeGroupTabs(event, onlyRight)
  if (workspaceDialogOpen.value && workspaceTabs.value.length !== beforeCount && current()) {
    workspaceDialogFocus = () => { if (current()) tabsControl.value?.focusActive() }
    workspaceDialogOpen.value = false
  }
}

function runReopenRecent(item: RecentlyClosed, event: MouseEvent) {
  const generation = workspaceDialogGeneration
  const opener = event.currentTarget
  const leavingDialog = opener instanceof HTMLElement ? opener.closest('[role="dialog"]') : null
  let closed = false
  let restore: (() => void) | undefined
  let settledFocus: Element | null = null
  workspaceDialogFocus = () => {
    closed = true
    settledFocus = document.activeElement
    restore?.()
  }
  workspaceDialogOpen.value = false
  void reopenRecent(item, event, {
    current: () => generation === workspaceDialogGeneration && !workspaceDialogOpen.value,
    focusLost: () => {
      const active = document.activeElement
      return active === document.body || active === opener ||
        (leavingDialog !== null && leavingDialog.contains(active)) ||
        (active !== null && active === settledFocus && (!active.isConnected || active.getAttribute('role') === 'menuitem'))
    },
    afterClose(focus) {
      restore = focus
      if (closed) focus()
    },
  })
}
function runCloseActiveTab() {
  const current = tab.value
  if (!current) return
  workspaceDialogOpen.value = false
  void closeTab(current)
}

function onMoreCommand(command: unknown) {
  switch (command) {
    case 'library': void nextTick(() => libraryRail.value?.open()); break
    case 'outline': void nextTick(() => activePaneRef.value?.openOutline()); break
    case 'quick-switch': void nextTick(() => quickSwitcher.value?.show(moreButtonElement())); break
    case 'new-draft': void router.push({ name: 'write', state: persistentWorkspace.value ? workspaceState : undefined }); break
    case 'workspace': openWorkspaceDialog(); break
    case 'open-saved-workspace': openSavedWorkspace(); break
    case 'canvases': void router.push('/admin/canvas'); break
    case 'assets': void router.push('/admin/assets'); break
    case 'withdraw': void submit('retract'); break
  }
}
</script>

<template>
  <main class="editor-page" tabindex="-1">
    <header class="studio-topbar">
      <div class="studio-topbar__left">
        <RouterLink class="studio-back" to="/admin/articles" :aria-label="t('author.write.back')">
          <span aria-hidden="true">←</span>
          <span class="studio-back__label">{{ t('author.write.back') }}</span>
        </RouterLink>
        <span class="studio-divider studio-desktop-only" aria-hidden="true" />
        <h1 class="studio-heading">{{ pageHeading }}</h1>
        <template v-if="authorizationReady && currentSession?.canAuthor">
          <ArticleLibraryRail ref="libraryRail" :article-id="tab?.articleId" :article-revision="original?.revision"
            :recent-opens-version="recentOpensVersion" :disabled="!canSwitch" :activate="navigateTo"
            :dock-target="leftDock" :fallback-opener="moreButtonElement" @visibility="onLibraryVisibility" />
          <span v-if="!showComparison" ref="outlineLauncherSlot" class="studio-topbar__slot" />
          <ArticleQuickSwitcher ref="quickSwitcher" :disabled="!canSwitch || revisionComparisonActive" :other-group="otherGroup"
            :activate="activateQuickResult" :article-href="quickResultHref" :hide-launcher="compactViewport" quiet-launcher
            @activated="focusQuickResult" />
        </template>
        <FsusTag v-if="editable && id !== undefined && !compactViewport" class="studio-desktop-only" size="sm" :tone="statusTagType">{{ statusLabel }}</FsusTag>
      </div>
      <div class="studio-topbar__right">
        <template v-if="editable && id !== undefined">
          <span v-if="retry" class="studio-action-slot">
            <FsusButton variant="primary" size="sm" :disabled="closingTabs || pending" @click="submit(retry)">{{ t('nav.retry') }}</FsusButton>
          </span>
          <span v-else class="studio-action-slot">
            <FsusButton native-type="button" size="sm" :disabled="cannotWrite || !articleDirty" @click="submit('save')">{{ t('author.write.saveDraft') }}</FsusButton>
          </span>
          <span v-if="!retry && original" class="studio-action-slot">
            <FsusButton native-type="button" size="sm" variant="ghost" :disabled="closingTabs || pending || hasConflict || recoveryBlocked"
              v-bind="{ 'data-testid': 'open-backdrop-darkroom-btn' }" @click="openBackdropDarkroom">
              {{ t('author.articleBackdrop.button') }}
            </FsusButton>
          </span>
          <span v-if="!retry" class="studio-action-slot">
            <FsusButton native-type="button" size="sm" :variant="original?.published ? 'default' : 'primary'"
              :disabled="!canPublish" @click="submit('publish')">
              {{ original?.published ? t('author.write.publishRevision') : t('author.write.publishArticle') }}
            </FsusButton>
          </span>
          <span v-if="original" class="studio-action-slot">
            <EditorInspector v-slot="{ ready: inspectorReady }" :pane-target="rightDock"
              :nested-modal-active="revisionComparisonActive || taxonomyModalActive || coverModalActive || backdropModalActive"
              :opened="persistentWorkspace ? !sourceInspectorPending && inspectorOpen : localInspectorOpen" @update:opened="onInspectorOpened">
            <ArticleCover :article-id="original.id" :revision="original.revision" :credential="credential"
              :can-change="canChangeCover" :valid-title="validTitle" :inspector-ready="inspectorReady"
              :save-cover="saveCover" @modal-change="setCoverModalActive" />
            <ArticleBackdropSection :article-id="original.id" :revision="original.revision" :credential="credential"
              :can-change="canChangeBackdrop" :inspector-ready="inspectorReady" :refresh-token="backdropRefreshToken"
              @open-darkroom="openBackdropDarkroom" />
            <template v-if="original.id > 0">
            <ArticleTaxonomy ref="taxonomyEditor" :article-id="original.id" :revision="original.revision" :identity="identityEpoch"
              :disabled="articleDirty || summaryDirty || pending || recoveryBlocked || !!retry || hasConflict"
              @change="setTaxonomyDirty" @save="submit('assign-taxonomy', $event)" @stale="markTaxonomyStale" @modal-change="setTaxonomyModalActive" />
            <ArticleSummary :key="`summary-${identityEpoch}`" ref="summaryEditor" :article-id="original.id" :revision="original.revision" :credential="credential"
              :can-change="canChangeSummary" :saving="summarySaving || (articlePending && summaryDirty)" :draft-dirty="articleDirty"
              :disabled-reason="summaryBlockReason ? t(summaryBlockReason) : ''" :source-target="summarySeek"
              :inspector-ready="inspectorReady" @source-revealed="finishSourceSeek" @change="setSummaryDirty" @save="saveSummary" />
            <ArticleProperties :article-id="original.id" :revision="original.revision" :identity="identityEpoch"
              :disabled="articleDirty || metadataDirty || articlePending || recoveryBlocked || !!retry || hasConflict"
              :source-target="propertySeek" :inspector-ready="inspectorReady && !recoveryBlocked"
              @pending="setPropertyPending" @source-revealed="finishPropertySeek" />
            <ArticleMedia :article-id="original.id" :revision="original.revision" :credential="credential" :can-publish="canPublishImages"
              :can-change="!!currentSession?.siteSessionId && !dirty && !pending && !recoveryBlocked && !retry && !hasConflict"
              @save="submit('save-attachment', undefined, undefined, undefined, undefined, $event)" @publish-images="publishSelectedImages" />
            <ArticleSchedule :key="`schedule-${identityEpoch}`" :article-id="original.id" :revision="original.revision"
              :can-change="editable && !dirty && !pending && !recoveryBlocked && !retry && !hasConflict"
              @schedule="submit('schedule-publication', undefined, undefined, $event)" />
            <ArticleRights :key="`rights-${identityEpoch}`" :article-id="original.id" :revision="original.revision"
              :can-change="editable && !dirty && !pending && !recoveryBlocked && !retry && !hasConflict"
              @save="submit('save-rights', undefined, undefined, undefined, $event)" />
            <RevisionHistory :key="identityEpoch" :article-id="original.id" :revision="original.revision"
              :historical-seek="historicalSeek" :inspector-ready="inspectorReady && !recoveryBlocked"
              :editor-draft="editable && !pending && !hasConflict && !recoveryBlocked ? original : undefined"
              :editor-summary="summaryEditor?.comparisonSummary" :editor-taxonomy="taxonomyEditor?.comparisonTaxonomy"
              :can-rollback="editable && !dirty && !pending && !recoveryBlocked && !retry && !hasConflict"
              @restore="submit('rollback-history', undefined, $event)" @comparison-modal="setRevisionComparisonActive"
              @historical-revealed="finishHistoricalSeek" @historical-closed="closeHistoricalSeek" />
            <FsusSettingsSection>
          <h3 class="inspector-section-title">{{ t('author.editorInspector.export') }}</h3>
              <div class="inspector-export-grid">
                <MarkdownExportControl v-for="format in exportFormats" :key="format ?? 'md'"
                  :article="original.id" :revision="original.revision" :selected="original.revision"
                  size="sm" block :disabled="pending || hasConflict" v-bind="format ? { format } : {}" />
              </div>
              <DocumentExportTasks :article="original.id" :revision="original.revision" :selected="original.revision"
                :active="inspectorReady && !revisionComparisonActive" :disabled="pending || hasConflict" />
              <AuthorPluginPreview :article="original.id" :revision="original.revision"
                :active="inspectorReady && !revisionComparisonActive" :disabled="!canPreviewPlugin" />
            </FsusSettingsSection>
            </template>
            <p v-else class="inspector-draft-note">{{ t('author.write.saveDraftForInspector') }}</p>
            </EditorInspector>
          </span>
        </template>
        <FsusDropdown v-if="authorizationReady && currentSession?.canAuthor" trigger="click" placement="bottom-end" @command="onMoreCommand">
          <FsusButton variant="ghost" ref="moreTrigger" class="studio-more-trigger" size="sm" native-type="button"
            v-bind="{ 'aria-label': t('author.write.moreActions') }">···</FsusButton>
          <template #dropdown>
            <FsusDropdownMenu>
              <template v-if="compactViewport">
                <FsusDropdownItem command="library" :disabled="!canSwitch">{{ t('author.articleLibraryRail.article.library') }}</FsusDropdownItem>
                <FsusDropdownItem v-if="editable" command="outline" :disabled="!canOpenOutlineFromMenu">{{ t('author.canvas.outline') }}</FsusDropdownItem>
                <FsusDropdownItem command="quick-switch" :disabled="!canSwitch || revisionComparisonActive">{{ t('author.articleQuickSwitcher.quick.switch.articles') }}</FsusDropdownItem>
              </template>
              <FsusDropdownItem command="new-draft" :divided="compactViewport">{{ t('author.write.newDraft') }}</FsusDropdownItem>
              <FsusDropdownItem command="workspace" :disabled="!canSwitch">{{ t('author.write.workspaceTools') }}</FsusDropdownItem>
              <FsusDropdownItem v-if="!persistentWorkspace && id !== undefined" command="open-saved-workspace" :disabled="!canSwitch">{{ t('author.write.openSavedWorkspace') }}</FsusDropdownItem>
              <FsusDropdownItem command="canvases">{{ t('page.canvas') }}</FsusDropdownItem>
              <FsusDropdownItem command="assets">{{ t('nav.assets') }}</FsusDropdownItem>
              <FsusDropdownItem v-if="editable && original?.published && !retry" command="withdraw" divided :disabled="cannotWrite || dirty">{{ t('author.write.withdraw') }}</FsusDropdownItem>
            </FsusDropdownMenu>
          </template>
        </FsusDropdown>
      </div>
    </header>

    <div v-if="showTabStrip || hasWorkspaceNotices" class="studio-subbar">
      <div v-if="showTabStrip" class="studio-tabs" :aria-label="t('page.article-workspace')">
        <WorkspaceTabs ref="tabsControl" :tabs="workspaceTabs" :disabled="!canSwitch" :workspace-revision="workspaceRevision"
          :can-move-background="canMoveBackgroundTab"
          @activate="navigateTo($event.articleId)" @pin="togglePin" @close="closeTab" @move="moveBackgroundTab" />
        <div v-if="twoSources && !showComparison" class="studio-tabs__groups" role="group" :aria-label="t('author.write.articleGroups')">
          <FsusButton variant="ghost" v-for="pane in selectedPanes" :key="pane.tab.sessionId" size="sm" native-type="button"
            :disabled="!canSwitch || pane.tab.active" @click="focusGroup(pane.tab)">
            {{ pane.tab.group === 'main' ? t('author.write.focusPrimaryGroup') : t('author.write.focusSecondaryGroup') }}
          </FsusButton>
        </div>
        <FsusButton variant="ghost" v-if="tab && (hasSecondaryGroup || activeGroupTabs.length > 1)" size="sm" native-type="button"
          @click="openWorkspaceDialog">
          {{ hasSecondaryGroup ? t('author.write.groupActions') : t('author.write.tabActions') }}
        </FsusButton>
      </div>
      <div v-if="hasWorkspaceNotices" class="studio-notices">
        <p v-if="opening" role="status">{{ t('author.write.openingArticle') }}</p>
        <p v-if="groupNotice" role="status">{{ groupNotice }}</p>
        <p v-if="navigationNotice" role="alert">{{ navigationNotice }}</p>
        <p v-if="layoutNotice" role="status">{{ layoutNotice }}</p>
        <p v-if="hasSecondaryGroup && persistentWorkspace && !supportsSavedGroups" role="status">{{ t('author.write.theSecondGroupStaysOpenInThisBrowser') }}</p>
        <p v-if="recentOpensNotice" role="status">{{ recentOpensNotice }}</p>
      </div>
    </div>

    <div class="studio-body">
      <div ref="leftDock" class="studio-dock studio-dock--left" />
      <div class="studio-canvas">
        <div v-if="!authorizationReady || loading" class="studio-state">
          <p role="status">{{ t('author.write.openingTheEditor') }}</p>
        </div>
        <div v-else-if="!currentSession?.canAuthor" class="studio-state">
          <FsusAlert :show-icon="false" :title="failure || t('author.write.logInWithAnAuthorAccountToWrite')" tone="info" :closable="false" />
          <p><RouterLink :to="{ name: 'login', query: { redirect: route.fullPath } }">{{ t('page.login') }}</RouterLink></p>
        </div>
        <section v-else-if="id === undefined" class="studio-empty" :aria-label="t('page.article-workspace')">
          <p class="studio-empty__prompt" role="status">{{ t('author.write.openAnArticleOrStartANewDraft') }}</p>
          <div class="studio-empty__actions">
            <span class="studio-action-slot">
              <FsusButton variant="primary" size="sm" native-type="button" @click="router.push({ name: 'write', state: persistentWorkspace ? workspaceState : undefined })">{{ t('author.write.newDraft') }}</FsusButton>
            </span>
            <span class="studio-action-slot">
              <FsusButton size="sm" native-type="button" :disabled="!canSwitch" @click="quickSwitcher?.show()">{{ t('author.articleQuickSwitcher.quick.switch.articles') }}</FsusButton>
            </span>
            <span class="studio-action-slot">
              <FsusButton size="sm" native-type="button" :disabled="!canSwitch" @click="libraryRail?.open()">{{ t('author.articleLibraryRail.article.library') }}</FsusButton>
            </span>
          </div>
          <form class="workspace-open studio-empty__form" @submit.prevent="openArticle()">
            <FsusFormItem :label="t('admin.moderation.m35')">
              <FsusInput ref="articleInput" :model-value="openInput" @update:model-value="openInput = String($event)" class="workspace-open-field" :disabled="!canSwitch" />
            </FsusFormItem>
            <div class="workspace-open__actions">
              <FsusButton native-type="submit" size="sm" :disabled="!canSwitch">{{ t('author.write.openArticle') }}</FsusButton>
              <RouterLink v-if="openAddress" class="workspace-open__link" :to="openAddress" target="_blank" rel="noopener">{{ t('author.write.openInBrowserTab') }}</RouterLink>
            </div>
          </form>
          <section v-if="recentlyClosed.length" class="studio-empty__recent">
            <h2>{{ t('author.write.recentlyClosed') }}</h2>
            <ul class="workspace-recent-list">
              <li v-for="item in recentlyClosed" :key="item.articleId">
                <FsusButton variant="ghost" size="sm" native-type="button" :disabled="!canSwitch" @click="reopenRecent(item, $event)">
                  {{ t('author.write.reopenTitle', { title: item.title }) }}
                </FsusButton>
              </li>
            </ul>
          </section>
        </section>
        <div v-else-if="!editable" class="studio-state">
          <FsusAlert :show-icon="false" :title="failure" tone="danger" :closable="false" />
          <FsusButton class="retry" @click="reload++">{{ t('reading.retry') }}</FsusButton>
        </div>
        <section
          v-if="authorizationReady && currentSession?.canAuthor && sourcePanes.length"
          v-show="editable"
          id="workspace-editor"
          class="editor-document"
          role="tabpanel"
          :aria-label="selectedPanelTitle"
        >
          <div ref="editorArea" class="editor-source" :class="{ 'editor-source--split': showComparison }"
            :style="{ gridTemplateColumns: splitColumns }">
            <WorkspaceSourcePane
              v-for="pane in sourcePanes"
              :key="pane.tab.sessionId"
              :ref="instance => setPaneRef(pane.tab.sessionId, instance)"
              :pane="pane"
              :focus="paneFocused(pane)"
              :concealed="!pane.selected || (!pane.tab.active && !showComparison)"
              :blocked="closingTabs || pending || metadataDirty || recoveryBlocked"
              :split="hasSecondaryGroup"
              :can-switch="canSwitch"
              :source-target="!summarySeek && sourceSeek?.sessionId === pane.tab.sessionId ? sourceSeek : undefined"
              :outline-launcher-target="outlineLauncherSlot"
              :outline-dock-target="leftDock"
              :outline-fallback-opener="moreButtonElement"
              @source-revealed="finishSourceSeek"
              @outline-visibility="onOutlineVisibility"
              @edit="(field, value, edits) => edit(pane, field, value, edits)"
              @activate="focusGroup(pane.tab)"
              @compose="changeComposition(pane, $event)"
            >
              <template #before>
                <template v-if="paneFocused(pane)">
                  <p v-if="notice" class="write-notice" role="status">
                    {{ notice }} <a v-if="publishedPath" :href="publishedPath" target="_blank" rel="noopener">{{ t('author.write.readThePublishedArticle') }}</a>
                  </p>
                  <FsusAlert v-if="failure" :title="failure" tone="danger" :closable="false" show-icon />
                  <FsusButton v-if="hasConflict" class="retry" size="sm" @click="reloadDraft">{{ t('author.write.loadLatestRevision') }}</FsusButton>
                  <p v-if="recoveryChecking" role="status">{{ t('author.write.checkingLocalDraftRecovery') }}</p>
                </template>
              </template>
              <template #import="{ launcherTarget }">
                <DraftMarkdownImport v-if="paneFocused(pane) && canImportDraft" :key="credentialEpoch"
                  :launcher-target="launcherTarget"
                  :has-existing-content="Boolean(pane.draft.title || pane.draft.body)"
                  :apply="draft => loadImportedDraft(pane, draft)" />
              </template>
              <template #after>
                <template v-if="paneFocused(pane)">
                  <p v-if="recoveryFailure" role="status">{{ t('author.write.localDraftRecoveryIsUnavailableSaveToKeep') }}</p>
                  <p v-if="!validBody" role="alert">{{ t('author.write.theArticleExceedsTheSizeLimit') }}</p>
                </template>
              </template>
            </WorkspaceSourcePane>
            <div v-if="showComparison && primaryPane" ref="splitter" class="workspace-splitter" role="separator" tabindex="0"
              :aria-label="t('author.write.resizeArticleGroups')" aria-orientation="vertical" :aria-controls="`workspace-source-${primaryPane.sessionId}`"
              :aria-valuemin="minimumShare" :aria-valuemax="100 - minimumShare" :aria-valuenow="primaryWidth"
              :aria-valuetext="t('author.write.primaryWidth', { width: primaryWidth })"
              @pointerdown="startResize" @pointermove="dragResize" @pointerup="endResize" @pointercancel="endResize"
              @lostpointercapture="endResize" @keydown="keyboardResize" />
          </div>
        </section>
      </div>
      <div ref="rightDock" class="studio-dock studio-dock--right" />
    </div>

    <FsusDialog
      v-if="authorizationReady && currentSession?.canAuthor"
      :open="Boolean(editable && recoveryItems.length)"
      :title="t('author.write.recoverAnUnsavedDraft')"
      width="min(42rem, calc(100vw - 2rem))"
      :close-on-click-backdrop="false"
      :close-on-escape="false"
      :show-close="false"
      destroy-on-close
    >
      <div class="studio-recovery">
        <p class="studio-recovery__lead">{{ t('author.write.unsavedTextIsStoredInThisBrowserFor') }}</p>
        <article v-for="item in recoveryItems" :key="`${item.writer}-${item.editSequence}`" class="studio-recovery__item">
          <div class="studio-recovery__item-head">
            <h3 class="studio-recovery__item-title">{{ item.title || t('author.write.untitledDraft') }}</h3>
            <p v-if="item.relationship === 'compare'" class="studio-recovery__item-note">{{ t('author.write.thisRecoveryCopyAndTheServerDraftHave') }}</p>
          </div>
          <details class="studio-recovery__compare">
            <summary class="studio-recovery__summary">{{ t('author.write.compareDrafts') }}</summary>
            <div class="studio-recovery__diff">
              <div class="studio-recovery__pane">
                <h4>{{ t('author.write.serverDraft') }}</h4>
                <pre>{{ original?.body }}</pre>
              </div>
              <div class="studio-recovery__pane studio-recovery__pane--local">
                <h4>{{ t('author.write.recoveryCopy') }}</h4>
                <pre>{{ item.body }}</pre>
              </div>
            </div>
          </details>
          <div class="studio-recovery__actions">
            <FsusButton size="sm" native-type="button" :disabled="pending || recoveryWorking" @click="recovery.remove(item)">{{ t('author.write.discardRecoveryCopy') }}</FsusButton>
            <FsusButton size="sm" variant="primary" native-type="button" :disabled="pending || recoveryWorking || articleDirty" @click="restoreDraft(item)">{{ t('author.write.restoreDraft') }}</FsusButton>
          </div>
        </article>
      </div>
    </FsusDialog>

    <FsusDialog v-if="authorizationReady && currentSession?.canAuthor" v-model:open="workspaceDialogOpen"
      :title="t('author.write.workspaceToolsTitle')" destroy-on-close width="min(34rem, calc(100vw - 2rem))"
      @open="onWorkspaceDialogOpen" @close="onWorkspaceDialogClose">
      <div class="workspace-dialog">
        <FsusSettingsSection class="workspace-dialog__section">
          <h3 class="inspector-section-title">{{ t('author.write.openArticle') }}</h3>
          <form class="workspace-open" @submit.prevent="submitOpenArticle(false)">
            <FsusFormItem :label="t('admin.moderation.m35')">
              <FsusInput ref="dialogArticleInput"
                :model-value="openInput" @update:model-value="openInput = String($event)" class="workspace-open-field" :disabled="!canSwitch" />
            </FsusFormItem>
            <div class="workspace-open__actions">
              <FsusButton native-type="submit" variant="primary" size="sm" :disabled="!canSwitch">{{ t('author.write.openArticle') }}</FsusButton>
              <FsusButton v-if="tab" native-type="button" size="sm" :disabled="!canSwitch || inputArticle === undefined"
                @click="submitOpenArticle(true)">{{ t('author.write.openInOtherGroup') }}</FsusButton>
              <RouterLink v-if="openAddress" class="workspace-open__link" :to="openAddress" target="_blank" rel="noopener">{{ t('author.write.openInBrowserTab') }}</RouterLink>
            </div>
          </form>
          <p v-if="navigationNotice" class="workspace-dialog__notice" role="alert">{{ navigationNotice }}</p>
        </FsusSettingsSection>

        <FsusSettingsSection v-if="tab" class="workspace-dialog__section">
          <h3 class="inspector-section-title">{{ hasSecondaryGroup ? t('author.write.groupActions') : activeGroupTabs.length > 1 ? t('author.write.tabActions') : t('author.write.currentArticle') }}</h3>
          <div class="workspace-dialog__actions">
            <template v-if="workspaceTabs.length === 1 && tab.risk !== 'blocked'">
              <FsusButton size="sm" native-type="button" :disabled="cannotPinActiveTab"
                v-bind="{ 'aria-label': t('author.workspaceTabs.pin.action', { action: tab.mode === 'pinned' ? t('author.workspaceTabs.unpin') : t('author.workspaceTabs.pin'), title: activeTabTitle }), 'aria-pressed': tab.mode === 'pinned' }"
                @click="togglePinFromDialog">{{ tab.mode === 'pinned' ? t('author.workspaceTabs.unpin') : t('author.workspaceTabs.pin') }}</FsusButton>
              <FsusButton size="sm" native-type="button" :disabled="!canSwitch"
                v-bind="{ 'aria-label': t('author.workspaceTabs.close.article', { title: activeTabTitle }) }"
                @click="runCloseActiveTab">{{ t('comment.close') }}</FsusButton>
            </template>
            <template v-if="hasSecondaryGroup">
              <FsusButton size="sm" native-type="button" :disabled="!canArrangeGroups || tab.group === 'main'" @click="runArrangeGroups('main')">{{ t('author.write.moveToPrimaryGroup') }}</FsusButton>
              <FsusButton size="sm" native-type="button" :disabled="!canArrangeGroups || tab.group === 'secondary'" @click="runArrangeGroups('secondary')">{{ t('author.write.moveToSecondaryGroup') }}</FsusButton>
              <FsusButton size="sm" native-type="button" :disabled="!canArrangeGroups" @click="runArrangeGroups()">{{ t('author.write.mergeGroups') }}</FsusButton>
              <FsusButton v-if="showComparison" size="sm" native-type="button" @click="runEqualizeGroups">{{ t('author.write.equalizeGroupWidths') }}</FsusButton>
            </template>
            <template v-if="activeGroupTabs.length > 1">
              <FsusButton size="sm" native-type="button" :disabled="!canCloseGroupTabs" @click="runCloseGroupTabs($event, false)">{{ t('author.write.closeOtherTabs') }}</FsusButton>
              <FsusButton size="sm" native-type="button" :disabled="!canCloseGroupTabs || activeGroupIndex === activeGroupTabs.length - 1"
                @click="runCloseGroupTabs($event, true)">{{ t('author.write.closeTabsToTheRight') }}</FsusButton>
            </template>
            <FsusButton variant="ghost" v-if="!persistentWorkspace && id !== undefined" size="sm" native-type="button" :disabled="!canSwitch"
              @click="workspaceDialogOpen = false; openSavedWorkspace()">{{ t('author.write.openSavedWorkspace') }}</FsusButton>
          </div>
        </FsusSettingsSection>

        <FsusSettingsSection v-if="recentlyClosed.length" class="workspace-dialog__section">
          <h3 class="inspector-section-title">{{ t('author.write.recentlyClosed') }}</h3>
          <ul class="workspace-recent-list">
            <li v-for="item in recentlyClosed" :key="item.articleId">
              <FsusButton variant="ghost" size="sm" native-type="button" :disabled="!canSwitch" @click="runReopenRecent(item, $event)">{{ t('author.write.reopenTitle', { title: item.title }) }}</FsusButton>
            </li>
          </ul>
        </FsusSettingsSection>
      </div>
    </FsusDialog>

    <ArticleBackdropDarkroom
      v-if="original && backdropDarkroomOpen"
      :open="backdropDarkroomOpen"
      :article-id="original.id"
      :revision="original.revision"
      :credential="credential"
      :draft-title="activeSourceDraft.title"
      :draft-body="activeSourceDraft.body"
      :can-change="canChangeBackdrop"
      :can-publish="canPublish"
      :save-backdrop="saveBackdrop"
      @close="closeBackdropDarkroom"
      @saved="onBackdropSaved"
      @published="onBackdropSaved"
    />
  </main>
</template>

<style scoped>
.editor-page { position: relative; display: grid; grid-template-columns: minmax(0, 1fr); grid-template-rows: auto auto minmax(0, 1fr); inline-size: 100%; block-size: 100dvh; overflow: clip; background: var(--fsus-page); }
.editor-page:not(:has(> .studio-subbar)) { grid-template-rows: auto minmax(0, 1fr); }
.studio-topbar { display: flex; align-items: center; justify-content: space-between; gap: var(--fsus-space-3); min-block-size: var(--fsus-menu-horizontal-height, 60px); padding-inline: var(--fsus-space-4); border-block-end: 1px solid var(--fsus-border); background: var(--fsus-paper); }
.studio-topbar__left, .studio-topbar__right { display: flex; align-items: center; gap: var(--fsus-space-2); min-inline-size: 0; }
.studio-topbar__right { flex: 0 0 auto; }
.studio-action-slot { display: inline-flex; align-items: center; flex: 0 0 auto; }
.studio-topbar__slot { display: contents; }
.studio-back { display: inline-flex; align-items: center; gap: var(--fsus-space-1); min-block-size: var(--fsus-control-height-action); padding-inline: var(--fsus-space-2); border-radius: var(--fsus-radius-control); color: var(--fsus-color-text-muted); font-size: var(--fsus-typography-body-md-size); font-weight: var(--fsus-typography-weight-medium); text-decoration: none; white-space: nowrap; transition: color var(--fsus-motion-control-fast) var(--fsus-motion-standard), background-color var(--fsus-motion-control-fast) var(--fsus-motion-standard); }
.studio-back:hover { color: var(--fsus-ink); background: var(--fsus-color-fill-light); }
.studio-back:focus-visible { outline: 2px solid var(--fsus-color-action-primary); outline-offset: 2px; }
.studio-divider { inline-size: 1px; block-size: 1rem; background: var(--fsus-border); flex: 0 0 auto; }
.studio-heading { margin: 0; font-size: var(--fsus-typography-body-md-size); font-weight: var(--fsus-typography-weight-medium); color: var(--fsus-ink); white-space: nowrap; }
.studio-more-trigger { font-weight: var(--fsus-typography-weight-bold); letter-spacing: .06em; min-inline-size: 2rem; padding-inline: var(--fsus-space-2); }
.studio-subbar { display: grid; border-block-end: 1px solid var(--fsus-border); background: var(--fsus-page); }
.studio-tabs { display: flex; align-items: center; gap: var(--fsus-space-2); min-inline-size: 0; padding-inline: var(--fsus-space-3); }
.studio-tabs__groups { display: inline-flex; align-items: center; gap: var(--fsus-space-1); flex: 0 0 auto; }
.studio-notices { display: flex; flex-wrap: wrap; align-items: center; gap: var(--fsus-space-1) var(--fsus-space-4); padding: var(--fsus-space-1) var(--fsus-space-4); background: var(--fsus-paper); border-block-start: 1px solid var(--fsus-border); }
.studio-subbar > .studio-notices:first-child { border-block-start: 0; }
.studio-notices p { margin: 0; font-size: var(--fsus-typography-caption-md-size); color: var(--fsus-color-text-muted); }
.studio-notices p[role="alert"] { color: var(--fsus-status-danger); }
.studio-body { display: grid; grid-template-columns: auto minmax(0, 1fr) auto; min-block-size: 0; min-inline-size: 0; overflow: hidden; }
.studio-dock { display: flex; min-block-size: 0; overflow: hidden; }
.studio-dock:empty { display: none; }
.studio-canvas { min-block-size: 0; min-inline-size: 0; overflow: auto; overscroll-behavior: contain; scrollbar-gutter: stable; padding-inline: var(--fsusblog-page-gutter); }
.studio-state, .studio-empty { inline-size: min(36rem, 100%); margin-inline: auto; padding-block: clamp(2rem, 8vh, 5rem); display: grid; gap: var(--fsus-space-4); }
.studio-empty__prompt { margin: 0; font-size: var(--fsus-typography-body-lg-size); color: var(--fsus-color-text-muted); }
.studio-empty__actions { display: flex; flex-wrap: wrap; gap: var(--fsus-space-2); }
.studio-empty__form { padding-block-start: var(--fsus-space-4); border-block-start: 1px solid var(--fsus-border); }
.studio-empty__recent h2 { margin: 0 0 var(--fsus-space-2); font-size: var(--fsus-typography-heading-sm-size); }
.editor-document { min-inline-size: 0; min-block-size: 100%; display: flex; flex-direction: column; }
.editor-source { display: grid; grid-template-columns: minmax(0, 1fr); flex: 1 1 auto; min-inline-size: 0; min-block-size: 100%; }
.editor-source--split { align-items: stretch; column-gap: 0; }
.editor-source--split > .workspace-source { grid-row: 1; grid-column: 1; }
.editor-source--split > .workspace-source--secondary { grid-column: 3; }
.workspace-splitter { position: relative; grid-row: 1; grid-column: 2; align-self: stretch; cursor: col-resize; touch-action: none; user-select: none; }
.workspace-splitter::before { position: absolute; inset-block: 0; inset-inline-start: 50%; inline-size: 1px; border-inline-start: 1px solid var(--fsus-border); content: ''; }
.workspace-splitter:hover::before, .workspace-splitter:focus-visible::before { border-inline-start-color: var(--fsus-color-action-primary); }
.workspace-splitter:focus-visible { outline: 2px solid var(--fsus-color-action-primary); outline-offset: -2px; }
.write-notice { margin: 0; font-size: var(--fsus-typography-body-md-size); color: var(--fsus-color-text-muted); }
.studio-recovery { display: grid; gap: var(--fsus-space-4); }
.studio-recovery__lead { margin: 0; font-size: var(--fsus-typography-caption-md-size); line-height: 1.6; color: var(--fsus-color-text-muted); }
.studio-recovery__item { display: grid; gap: var(--fsus-space-3); padding: var(--fsus-space-4); border: 1px solid var(--fsus-color-border-lighter); border-radius: var(--fsus-radius-panel); background: var(--fsus-page); }
.studio-recovery__item-head { display: grid; gap: var(--fsus-space-1); }
.studio-recovery__item-title { margin: 0; font-size: var(--fsus-typography-body-md-size); font-weight: var(--fsus-typography-weight-medium); line-height: 1.4; color: var(--fsus-ink); overflow-wrap: anywhere; }
.studio-recovery__item-note { margin: 0; font-size: var(--fsus-typography-caption-md-size); line-height: 1.5; color: var(--fsus-color-text-muted); }
.studio-recovery__compare { display: grid; }
.studio-recovery__summary { list-style: none; display: inline-flex; align-items: center; gap: var(--fsus-space-2); inline-size: fit-content; min-block-size: 2rem; padding: var(--fsus-space-1) var(--fsus-space-2); margin-inline-start: calc(var(--fsus-space-2) * -1); border-radius: var(--fsus-radius-control); color: var(--fsus-color-text-muted); font-size: var(--fsus-typography-caption-md-size); font-weight: var(--fsus-typography-weight-medium); cursor: pointer; user-select: none; transition: color var(--fsus-motion-control-fast) var(--fsus-motion-standard), background-color var(--fsus-motion-control-fast) var(--fsus-motion-standard); }
.studio-recovery__summary::-webkit-details-marker { display: none; }
.studio-recovery__summary::before { content: ""; inline-size: .45rem; block-size: .45rem; flex-shrink: 0; border-inline-end: 1.5px solid currentColor; border-block-end: 1.5px solid currentColor; rotate: -45deg; translate: -1px 0; }
.studio-recovery__compare[open] > .studio-recovery__summary::before { rotate: 45deg; translate: 0 -1px; }
@media (prefers-reduced-motion: no-preference) {
  .studio-recovery__summary::before { transition: rotate var(--fsus-motion-control-fast) var(--fsus-motion-standard), translate var(--fsus-motion-control-fast) var(--fsus-motion-standard); }
}
.studio-recovery__summary:hover { color: var(--fsus-ink); background: var(--fsus-color-fill-light); }
.studio-recovery__summary:focus-visible { outline: 2px solid var(--fsus-color-action-primary); outline-offset: 2px; }
.studio-recovery__compare::details-content { interpolate-size: allow-keywords; overflow: clip; contain: layout; }
.studio-recovery__compare:not([open])::details-content { block-size: 0; }
@media (prefers-reduced-motion: no-preference) {
  .studio-recovery__compare::details-content { transition: block-size, content-visibility, display; transition-duration: var(--fsus-motion-control); transition-timing-function: var(--fsus-motion-standard); transition-behavior: allow-discrete; }
}
.studio-recovery__diff { display: grid; grid-template-columns: repeat(auto-fit, minmax(min(100%, 15rem), 1fr)); gap: var(--fsus-space-3); padding-block-start: var(--fsus-space-2); }
.studio-recovery__pane { display: grid; grid-template-rows: auto minmax(0, 1fr); min-inline-size: 0; border: 1px solid var(--fsus-color-border-lighter); border-radius: var(--fsus-radius-control); background: var(--fsus-paper); overflow: hidden; }
.studio-recovery__pane h4 { margin: 0; padding: var(--fsus-space-2) var(--fsus-space-3); border-block-end: 1px solid var(--fsus-color-border-lighter); background: var(--fsus-color-fill-light); font-size: var(--fsus-typography-caption-sm-size); font-weight: var(--fsus-typography-weight-medium); line-height: 1.3; color: var(--fsus-color-text-muted); }
.studio-recovery__pane--local h4 { color: var(--fsus-scholarly-blue); }
.studio-recovery__pane pre { margin: 0; padding: var(--fsus-space-3); max-block-size: 13rem; overflow: auto; overscroll-behavior: contain; font-family: var(--fsus-typography-family-monospace, ui-monospace, SFMono-Regular, Menlo, Monaco, Consolas, monospace); font-size: var(--fsus-typography-caption-md-size); line-height: 1.6; white-space: pre-wrap; overflow-wrap: anywhere; color: var(--fsus-ink); }
.studio-recovery__actions { display: flex; flex-wrap: wrap; justify-content: flex-end; gap: var(--fsus-space-2); padding-block-start: var(--fsus-space-3); border-block-start: 1px solid var(--fsus-color-border-lighter); }
.workspace-dialog, .workspace-open { display: grid; gap: var(--fsus-space-2); }
.workspace-dialog__section:first-child { border-block-start: 0; padding-block-start: 0; }
.workspace-open label { font-size: var(--fsus-typography-caption-md-size); color: var(--fsus-color-text-muted); }
.workspace-open-field { max-inline-size: min(100%, 16rem); }
.workspace-open__actions, .workspace-dialog__actions { display: flex; flex-wrap: wrap; align-items: center; gap: var(--fsus-space-2); }
.workspace-open__link { font-size: var(--fsus-typography-body-md-size); color: var(--fsus-color-action-primary); text-decoration: none; }
.workspace-open__link:hover, .workspace-open__link:focus-visible { text-decoration: underline; }
.workspace-dialog__notice { margin: var(--fsus-space-2) 0 0; font-size: var(--fsus-typography-caption-md-size); color: var(--fsus-status-danger); }
.workspace-recent-list { display: grid; gap: var(--fsus-space-1); margin: 0; padding: 0; list-style: none; }
.inspector-draft-note { margin: 0; font-size: var(--fsus-typography-caption-md-size); line-height: 1.55; color: var(--fsus-color-text-muted); }
.inspector-export-grid { display: grid; grid-template-columns: repeat(auto-fit, minmax(min(100%, 10rem), 1fr)); gap: var(--fsus-space-2); min-inline-size: 0; }
@media (max-width: 1023px) {
  .studio-topbar { gap: var(--fsus-space-1); min-block-size: 56px; padding-inline: var(--fsus-space-2); }
  .studio-topbar__left { flex: 0 0 auto; gap: var(--fsus-space-1); }
  .studio-topbar__right { flex: 0 1 auto; gap: var(--fsus-space-1); max-inline-size: calc(100% - 2.5rem); overflow-x: auto; scrollbar-width: none; }
  .studio-topbar__right::-webkit-scrollbar, .studio-desktop-only, .studio-dock { display: none; }
  .studio-heading, .studio-back__label { position: absolute; inline-size: 1px; block-size: 1px; margin: -1px; padding: 0; overflow: hidden; clip-path: inset(50%); white-space: nowrap; }
  .studio-back { min-inline-size: var(--fsus-control-height); min-block-size: var(--fsus-control-height); justify-content: center; padding-inline: var(--fsus-space-1); }
  .studio-tabs { padding: var(--fsus-space-2); flex-wrap: wrap; }
  .studio-body { grid-template-columns: minmax(0, 1fr); }
  .studio-canvas { padding-inline: var(--fsus-space-3); }
}
@media (prefers-reduced-motion: reduce) {
  .studio-back, .studio-recovery__summary { transition-duration: 1ms; }
}
@media (max-width: 360px) {
  .studio-topbar { gap: 2px; padding-inline: var(--fsus-space-1); }
  .studio-topbar__right { gap: 2px; }
  .studio-back { min-inline-size: 1.75rem; padding-inline: 2px; }
  .studio-more-trigger { min-inline-size: 1.75rem; padding-inline: var(--fsus-space-1); }
}
</style>
