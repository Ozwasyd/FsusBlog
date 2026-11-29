<script setup lang="ts">
import { t } from '../siteLocale'
import { computed, ref, shallowRef, useId, watch } from 'vue'
import { FsusAlert, FsusButton, FsusInput, FsusFormItem } from '@ozwasyd/fsusui'
import { draftSummary, type DraftSummaryEdit } from '../../../Contracts/article-summary-client'
import type { ArticleSummary } from '../../../Contracts/article-summary'
import { ApiError } from '../../../Contracts/client'
import { WireLimits } from '../../../Contracts/wire.generated'
import type { EditorSourceSeek } from './canvasEditorHandoff'
import { textareaSourceRange, verifySourceMatch } from './sourceCoordinates'

type SummarySeek = Extract<EditorSourceSeek, { kind: 'search' }>

const props = defineProps<{
  articleId: number
  revision: bigint
  credential?: string
  canChange: boolean
  saving: boolean
  draftDirty?: boolean
  disabledReason?: string
  sourceTarget?: SummarySeek
  inspectorReady: boolean
}>()
const emit = defineEmits<{
  change: [dirty: boolean]; save: [edit: DraftSummaryEdit]
  sourceRevealed: [target: SummarySeek, success: boolean]
}>()
const descriptionId = useId()
const disabledReasonId = useId()
const opened = ref(false)
const expanded = ref(false)
const disclosure = ref<HTMLDetailsElement>()
const retry = ref(0)
const loaded = shallowRef<ArticleSummary>()
const text = ref('')
const input = ref<InstanceType<typeof FsusInput>>()
const loading = ref(false)
const error = ref('')
const dirty = computed(() => !!loaded.value && text.value !== loaded.value.text)
const valid = computed(() => text.value.length <= WireLimits.ArticleSummaryEditChars &&
  !/[\x00-\x08\x0b\x0c\x0e-\x1f\x7f-\x9f]/.test(text.value))
const describedBy = computed(() =>
  !props.canChange && !props.saving && props.disabledReason ? `${descriptionId} ${disabledReasonId}` : descriptionId)
const comparisonSummary = computed<DraftSummaryEdit | undefined>(() => {
  const summary = loaded.value
  if (dirty.value && summary && props.credential)
    return { articleId: summary.id, revision: summary.revision, credential: props.credential, text: text.value }
})
defineExpose({ comparisonSummary })

watch(dirty, value => emit('change', value), { flush: 'sync' })
let lastRetry = retry.value
watch(() => [props.articleId, props.revision, props.credential, opened.value, retry.value, props.saving] as const,
  async ([articleId, revision, credential, requested, retryAttempt, saving], _, cleanup) => {
    const retried = retryAttempt !== lastRetry
    lastRetry = retryAttempt
    if (!requested || !credential) {
      loaded.value = undefined
      text.value = ''
      loading.value = false
      error.value = ''
      return
    }
    if (saving) return
    if (!retried && loaded.value?.id === articleId && loaded.value.revision === revision) return
    const read = new AbortController()
    cleanup(() => read.abort())
    loaded.value = undefined
    text.value = ''
    loading.value = true
    error.value = ''
    try {
      const summary = await draftSummary(articleId, revision, credential, read.signal)
      if (read.signal.aborted) return
      text.value = summary.text
      loaded.value = summary
    } catch (failure) {
      if (read.signal.aborted) return
      error.value = failure instanceof ApiError && failure.status === 409
        ? t('author.articleSummary.this.summary.no.longer.matches.the.open.draft.revision')
        : t('author.articleSummary.could.not.load.the.article.summary')
    } finally {
      if (!read.signal.aborted) loading.value = false
    }
  }, { flush: 'sync' })

watch([() => props.sourceTarget, () => props.canChange, () => props.inspectorReady], ([seek, canChange, inspectorReady]) => {
  if (!seek) return
  if (!canChange || !inspectorReady) return
  if (seek.target.field !== 'summary' || !seek.current() || dirty.value) {
    emit('sourceRevealed', seek, false)
    return
  }
  expanded.value = true
  opened.value = true
}, { immediate: true, flush: 'post' })

watch([() => props.sourceTarget, () => props.inspectorReady, expanded, loading, loaded, error, input],
  async ([seek, inspectorReady, visible, working, summary, failure, control], _, cleanup) => {
    if (!seek || !inspectorReady || !visible || working) return
    if (failure) { emit('sourceRevealed', seek, false); return }
    const textarea = control?.ref
    if (!summary || !(textarea instanceof HTMLTextAreaElement)) return
    let active = true
    cleanup(() => { active = false })
    const current = () => active && props.sourceTarget === seek && seek.current() && props.inspectorReady &&
      disclosure.value?.open === true && props.canChange && !dirty.value && loaded.value === summary && text.value === summary.text &&
      props.articleId === summary.id && props.revision === summary.revision && seek.target.field === 'summary' &&
      seek.target.articleId === summary.id && seek.target.revision === summary.revision && input.value?.ref === textarea &&
      textarea.isConnected && !textarea.disabled && !textarea.readOnly && !textarea.closest('[inert]') && textarea.getClientRects().length > 0
    const previousFocus = document.activeElement
    let success = false
    try {
      const { sourceStart: start, sourceEnd: end } = seek.target
      if (current() && await verifySourceMatch(summary.text, seek.target) && current() && document.activeElement === previousFocus) {
        const range = textareaSourceRange(summary.text, textarea.value, { start, end }, 'native')
        if (range) {
          const value = textarea.value
          textarea.focus()
          if (current() && textarea.value === value && document.activeElement === textarea) {
            textarea.setSelectionRange(range.start, range.end)
            success = current() && document.activeElement === textarea && textarea.value === value &&
              textarea.selectionStart === range.start && textarea.selectionEnd === range.end
          }
        }
      }
    } catch {
      // Keep the saved summary open if the source could not be verified.
    } finally {
      if (active && props.sourceTarget === seek) emit('sourceRevealed', seek, success)
    }
  }, { flush: 'post' })

function toggle(event: Event) {
  expanded.value = (event.currentTarget as HTMLDetailsElement).open
  if (expanded.value) opened.value = true
  else if (props.sourceTarget) emit('sourceRevealed', props.sourceTarget, false)
}

function setText(value: string) {
  text.value = value
  input.value?.focus()
}

function save() {
  const { credential, articleId, revision } = props
  if (!loaded.value || !credential || !props.canChange || !dirty.value || !valid.value) return
  emit('save', { articleId, revision, credential, text: text.value })
}
</script>

<template>
  <details ref="disclosure" class="article-summary" :open="expanded" @toggle="toggle">
    <summary>{{ t('author.articleSummary.article.summary') }}</summary>
    <p v-if="loading" class="summary-status" role="status">{{ t('author.articleSummary.loading.summary') }}</p>
    <div v-else-if="error" class="summary-fields">
      <FsusAlert :show-icon="false" :title="error" tone="danger" :closable="false" />
      <div class="summary-actions">
        <FsusButton variant="ghost" size="sm" native-type="button" @click="retry++">{{ t('author.articleSummary.retry.summary') }}</FsusButton>
      </div>
    </div>
    <div v-else-if="loaded" class="summary-fields">
      <p :id="descriptionId" class="summary-note">{{ t('author.articleSummary.leave.empty.to.use.the.generated.summary') }}</p>
      <FsusFormItem :label="t('author.articleSummary.summary.text')">
        <FsusInput ref="input" :model-value="text" @update:model-value="text = String($event)" type="textarea" :disabled="!canChange"
          :maxlength="WireLimits.ArticleSummaryEditChars" v-bind="{ 'aria-describedby': describedBy }" />
      </FsusFormItem>
      <p v-if="dirty && !valid" class="summary-status" role="status">{{ t('author.articleSummary.use.plain.text.up.to.characters', { p0: String(WireLimits.ArticleSummaryEditChars) }) }}</p>
      <p v-else-if="saving" class="summary-status" role="status">{{ t('author.articleSummary.saving.summary') }}</p>
      <p v-else-if="!canChange && disabledReason" :id="disabledReasonId" class="summary-status" role="status">{{ disabledReason }}</p>
      <p v-else-if="draftDirty" class="summary-status">{{ t('author.articleSummary.saving.summary.also.saves.draft') }}</p>
      <div class="summary-actions">
        <FsusButton native-type="button" size="sm" :disabled="!canChange || !dirty || !valid" @click="save">{{ t('author.articleSummary.save.summary') }}</FsusButton>
        <FsusButton variant="ghost" v-if="text" native-type="button" size="sm" :disabled="!canChange" @click="setText('')">{{ t('author.articleSummary.clear.summary') }}</FsusButton>
        <FsusButton variant="ghost" v-if="dirty" native-type="button" size="sm" :disabled="!canChange" @click="setText(loaded.text)">{{ t('author.articleSummary.discard.summary.changes') }}</FsusButton>
      </div>
    </div>
  </details>
</template>

<style scoped>
summary { cursor: pointer; }
.summary-fields { display: grid; gap: var(--fsus-space-3); padding-block: var(--fsus-space-2) 0; }
.summary-status, .summary-note { margin: 0; font-size: var(--fsus-typography-caption-md-size); line-height: 1.5; color: var(--fsus-color-text-muted); }
.summary-status { padding-block-start: var(--fsus-space-1); }
.summary-actions { display: flex; flex-wrap: wrap; gap: var(--fsus-space-2); }
</style>
