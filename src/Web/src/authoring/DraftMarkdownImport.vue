<script setup lang="ts">
import { t } from '../siteLocale'
import { draftMarkdownErrorMessage } from './draftMarkdownErrorMessage'
import { computed, nextTick, onScopeDispose, ref, useId } from 'vue'
import { FsusAlert, FsusButton, FsusFormItem, FsusInput } from '@ozwasyd/fsusui'
import {
  maxDraftMarkdownCharacters, parseDraftMarkdown, readDraftMarkdownFile, suggestDraftMarkdownTitle,
  type DraftMarkdown,
} from './draftMarkdownImport'

const props = defineProps<{
  hasExistingContent?: boolean
  apply: (draft: DraftMarkdown) => boolean | Promise<boolean>
}>()
const open = ref(false)
const reading = ref(false)
const applying = ref(false)
const source = ref('')
const title = ref('')
const selectedFileName = ref('')
const titleAutoFilled = ref(false)
const error = ref('')
const errorField = ref<'' | 'source' | 'title'>('')
const input = ref<InstanceType<typeof FsusInput>>()
const titleInput = ref<InstanceType<typeof FsusInput>>()
const fileInput = ref<HTMLInputElement>()
const launcher = ref<InstanceType<typeof FsusButton>>()
const id = useId()
const sourceAttributes = computed(() => ({
  rows: 6,
  maxlength: maxDraftMarkdownCharacters,
  invalid: errorField.value === 'source' && Boolean(error.value),
  ...(errorField.value === 'source' && error.value ? { 'aria-describedby': `${id}-error` } : {}),
}))
const titleAttributes = computed(() => ({
  maxlength: 256,
  invalid: errorField.value === 'title' && Boolean(error.value),
  ...(errorField.value === 'title' && error.value ? { 'aria-describedby': `${id}-error` } : {}),
}))
let readTicket = 0

function resetPanel() {
  ++readTicket
  open.value = false
  reading.value = false
  source.value = ''
  title.value = ''
  selectedFileName.value = ''
  titleAutoFilled.value = false
  error.value = ''
  errorField.value = ''
  if (fileInput.value) fileInput.value.value = ''
}

function maybeSuggestTitle(content: string, fileName?: string) {
  if (title.value.trim() && !titleAutoFilled.value) return
  const suggested = suggestDraftMarkdownTitle(content, fileName)
  if (suggested) {
    title.value = suggested
    titleAutoFilled.value = true
  } else if (titleAutoFilled.value && (!content.trim() || fileName !== undefined)) {
    title.value = ''
    titleAutoFilled.value = false
  }
}

async function begin() {
  open.value = true
  await nextTick()
  if (open.value) input.value?.focus()
}

async function cancel() {
  resetPanel()
  await nextTick()
  if (!open.value && launcher.value?.ref instanceof HTMLElement) launcher.value.ref.focus()
}

function paste(value: string | number) {
  const next = String(value)
  ++readTicket
  reading.value = false
  source.value = next
  selectedFileName.value = ''
  if (fileInput.value) fileInput.value.value = ''
  error.value = ''
  errorField.value = ''
  maybeSuggestTitle(next)
}

function editTitle(value: string | number) {
  title.value = String(value)
  titleAutoFilled.value = false
  error.value = ''
  if (errorField.value === 'title') errorField.value = ''
}

function prepareFilePick(event: Event) {
  if (event.target instanceof HTMLInputElement) event.target.value = ''
}

async function chooseFile(event: Event) {
  if (!(event.target instanceof HTMLInputElement)) return
  const inputElement = event.target
  const file = inputElement.files?.[0]
  if (!file) return
  const ticket = ++readTicket
  reading.value = true
  source.value = ''
  selectedFileName.value = ''
  error.value = ''
  errorField.value = ''
  try {
    const content = await readDraftMarkdownFile(file)
    if (ticket === readTicket) {
      source.value = content
      selectedFileName.value = file.name
      maybeSuggestTitle(content, file.name)
    }
  } catch (cause) {
    if (inputElement.isConnected) inputElement.value = ''
    if (ticket === readTicket && cause instanceof Error) {
      error.value = draftMarkdownErrorMessage(cause.message)
      errorField.value = 'source'
    }
  } finally {
    if (ticket === readTicket) reading.value = false
  }
}

async function load() {
  if (reading.value || applying.value) return
  error.value = ''
  errorField.value = ''
  let parsed: DraftMarkdown
  try {
    parsed = parseDraftMarkdown(source.value, title.value)
  } catch (cause) {
    if (cause instanceof Error) {
      error.value = draftMarkdownErrorMessage(cause.message)
      if (cause.message === 'Enter a valid title for the draft.') {
        errorField.value = 'title'
        await nextTick()
        titleInput.value?.focus()
      } else {
        errorField.value = 'source'
        await nextTick()
        input.value?.focus()
      }
    }
    return
  }
  applying.value = true
  try {
    if (await props.apply(parsed)) resetPanel()
  } finally {
    applying.value = false
  }
}

onScopeDispose(() => { ++readTicket })
</script>

<template>
  <FsusButton variant="ghost" v-if="!open" ref="launcher" size="sm" native-type="button" @click="begin">{{ t('author.draftMarkdownImport.import.markdown') }}</FsusButton>
  <section v-else :aria-labelledby="`${id}-heading`" class="markdown-import">
    <h3 :id="`${id}-heading`">{{ t('author.draftMarkdownImport.import.markdown') }}</h3>
    <p v-if="hasExistingContent" class="markdown-import__hint">{{ t('author.draftMarkdownImport.replace.hint') }}</p>
    <label :for="`${id}-file`">{{ t('author.draftMarkdownImport.markdown.file') }}</label>
    <input :id="`${id}-file`" ref="fileInput" type="file" accept=".md,.markdown,text/markdown,text/plain" @click="prepareFilePick" @change="chooseFile" />
    <p v-if="selectedFileName" class="markdown-import__hint" role="status">{{ t('author.draftMarkdownImport.file.loaded', { name: selectedFileName }) }}</p>
    <FsusFormItem :label="t('author.draftMarkdownImport.markdown.to.import')">
      <FsusInput ref="input" :model-value="source" type="textarea"
        v-bind="sourceAttributes" @update:model-value="paste" />
    </FsusFormItem>
    <FsusFormItem :label="t('author.draftMarkdownImport.title.for.plain.markdown')">
      <FsusInput ref="titleInput" :model-value="title"
        v-bind="titleAttributes" @update:model-value="editTitle" />
    </FsusFormItem>
    <div v-if="error" :id="`${id}-error`">
      <FsusAlert :show-icon="false" :title="error" tone="danger" :closable="false" />
    </div>
    <div class="markdown-import__actions">
      <FsusButton variant="primary" size="sm" native-type="button" :loading="reading || applying" @click="load">{{ t('author.draftMarkdownImport.load.into.draft') }}</FsusButton>
      <FsusButton size="sm" native-type="button" :disabled="applying" @click="cancel">{{ t('author.draftMarkdownImport.cancel.import') }}</FsusButton>
    </div>
  </section>
</template>

<style scoped>
.markdown-import {
  display: grid;
  gap: var(--fsus-space-2);
  margin-block: var(--fsus-space-2);
  padding: var(--fsus-space-4);
  border: 1px solid var(--fsus-border);
  border-radius: var(--fsus-radius-panel);
  background: var(--fsus-paper);
}
.markdown-import h3 { margin: 0; font-size: var(--fsus-typography-heading-sm-size); }
.markdown-import label, .markdown-import__hint { margin: 0; font-size: .8125rem; color: var(--fsus-color-text-muted); }
.markdown-import input { min-inline-size: 0; max-inline-size: 100%; }
.markdown-import__actions { display: flex; flex-wrap: wrap; gap: var(--fsus-space-2); margin-block-start: var(--fsus-space-1); }
</style>
