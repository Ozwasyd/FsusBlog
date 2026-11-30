import { defineComponent, h, nextTick, ref, render, type VNodeChild } from 'vue'
import { FsusButton, FsusDialog, FsusRadio, FsusRadioGroup } from '@ozwasyd/fsusui'
import { t } from '../siteLocale'
import { closeRiskMessageKey } from './writeCommandAdapter'
import type { ProtectedCloseChoice } from './writeWorkspaceController'
import type { ClosePlan, WorkspaceTab } from './workspaceRegistry'

// The workspace owns this decision form; FsusDialog owns its modal/focus behavior.
function decide<T>(input: Readonly<{
  title: string
  message: () => VNodeChild
  confirmText: string
  accept: () => T | undefined
  enabled?: () => boolean
  destructive?: boolean
}>): Promise<T | undefined> {
  if (typeof document === 'undefined') return Promise.resolve(undefined)
  return new Promise<T | undefined>(resolve => {
    const container = document.createElement('div')
    document.body.appendChild(container)
    const open = ref(true)
    let settled = false
    function finish(value?: T) {
      if (settled) return
      settled = true
      open.value = false
      // Let the public focus trap observe the closed model before removing its host.
      void nextTick(() => {
        render(null, container)
        container.remove()
        resolve(value)
      })
    }
    const decision = defineComponent({
      setup: () => () => h(FsusDialog, {
        open: open.value,
        title: input.title,
        width: 'min(34rem, calc(100vw - 2rem))',
        teleported: false,
        destroyOnClose: true,
        closeOnClickBackdrop: false,
        'onUpdate:open': (value: boolean) => { if (!value) finish() },
      }, {
        default: input.message,
        footer: () => [
          h(FsusButton, { variant: 'ghost', onClick: () => finish() }, () => t('author.write.keepWriting')),
          h(FsusButton, {
            variant: input.destructive ? 'danger' : 'primary',
            disabled: input.enabled ? !input.enabled() : false,
            onClick: () => finish(input.accept()),
          }, () => input.confirmText),
        ],
      }),
    })
    render(h(decision), container)
  })
}

export async function confirmProtectedCloseDialog(input: Readonly<{
  plan: ClosePlan
  hasKeepCopies: boolean
  canSave: boolean
  canDiscard: boolean
  current: () => boolean
}>): Promise<ProtectedCloseChoice> {
  const { plan, hasKeepCopies, canSave, canDiscard, current } = input
  const choice = ref<'keep' | 'discard' | 'save'>(hasKeepCopies ? 'keep' : 'save')
  const allowed = () => current() && (
    choice.value === 'keep' ? hasKeepCopies : choice.value === 'save' ? canSave : canDiscard)
  return await decide({
    title: t('author.write.closeTabsWithUnsavedEdits'),
    confirmText: t('author.write.closeTabs'),
    enabled: allowed,
    accept: () => allowed() ? choice.value : undefined,
    message: () => current() ? h('div', [
      h('ul', {
        'aria-label': t('author.write.tabsToClose'),
        tabindex: 0,
        style: { maxBlockSize: 'min(40vh, 16rem)', overflowY: 'auto', overflowWrap: 'anywhere', paddingInlineStart: '1.5rem' },
      }, plan.tabs.map(({ title, risk, articleId, sessionId }) => h('li', { key: sessionId },
        `${title} (${risk === 'clean' ? t('author.write.upToDate') : t(closeRiskMessageKey[risk])})${articleId ? t('author.write.articleSuffix', { id: articleId }) : ''}`))),
      h(FsusRadioGroup, {
        modelValue: choice.value,
        'aria-label': t('author.write.unsavedEdits'),
        style: { display: 'grid', justifyItems: 'start' },
        'onUpdate:modelValue': (value: unknown) => {
          if (value === 'keep' || value === 'discard' || value === 'save') choice.value = value
        },
      }, {
        default: () => [
          hasKeepCopies ? h(FsusRadio, { value: 'keep' }, () => t('author.write.keepBrowserRecoveryCopies')) : null,
          canSave ? h(FsusRadio, { value: 'save' }, () => t('author.write.saveDraftsBeforeClosing')) : null,
          canDiscard ? h(FsusRadio, { value: 'discard' }, () => t('author.write.discardUnsavedEditsFromThisBrowser')) : null,
        ],
      }),
    ]) : h('p', t('author.write.theWorkspaceChangedWhileThisConfirmationWasOpen')),
  }) ?? 'cancelled'
}

export async function confirmDiscardTabDialog(title: string): Promise<boolean> {
  return await decide({
    title: t('author.write.closeArticleTab'),
    message: () => h('p', t('author.write.discardTitle', { title })),
    confirmText: t('author.write.discardChanges'),
    destructive: true,
    accept: () => true,
  }) ?? false
}

export async function confirmLeaveDialog(candidates: readonly WorkspaceTab[]): Promise<boolean> {
  return await decide({
    title: t('author.write.discardUnsavedChanges'),
    message: () => h('p', candidates.length === 1
      ? t('author.write.yourChangesWillBeLostIfYouLeave')
      : t('author.write.discardTitles', { titles: candidates.map(item => item.title).join(', ') })),
    confirmText: t('author.write.discardChanges'),
    destructive: true,
    accept: () => true,
  }) ?? false
}
