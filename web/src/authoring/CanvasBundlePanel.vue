<script setup lang="ts">
import { t, type MessageKey } from '../siteLocale'
import { computed, nextTick, onScopeDispose, ref, shallowRef, watch } from 'vue'
import { FsusAlert, FsusButton, FsusDialog, FsusInlineActions, FsusInput } from '@ozwasyd/fsusui'
import { ApiError } from '../../contracts/client'
import { WireLimits } from '../../contracts/wire-constants.generated'
import { canvasBundle, type CanvasBundleExecute, type CanvasBundleMapping, type CanvasBundlePlan } from '../../contracts/canvas-bundle'

const props = defineProps<{ disabled: boolean }>()
const emit = defineEmits<{ imported: [id: string], pending: [value: boolean], expired: [] }>()
const open = ref(false)
const opener = ref<HTMLElement>()
const plan = shallowRef<CanvasBundlePlan>()
const selected = shallowRef<Uint8Array>()
const retry = shallowRef<CanvasBundleExecute>()
const mappings = ref<Record<number, { article: string; pin: string }>>({})
const page = ref(0)
const status = ref<MessageKey | ''>('')
const error = ref<MessageKey | ''>('')
const loading = ref(false)
const applying = ref(false)
let active: AbortController | undefined

const size = 20
const shown = computed(() => plan.value?.references.slice(page.value * size, (page.value + 1) * size) ?? [])
const refs = computed(() => plan.value?.references.length ?? 0)
const mapped = computed(() => {
  const valid: CanvasBundleMapping[] = []
  for (const reference of plan.value?.references ?? []) {
    const value = mappings.value[reference.slot]
    if (!value || !/^[1-9][0-9]{0,9}$/.test(value.article) || Number(value.article) > 2_147_483_647) continue
    const pinned = reference.pinned
    if (pinned && (!/^[1-9][0-9]{0,18}$/.test(value.pin) || BigInt(value.pin) > 9_223_372_036_854_775_807n)) continue
    valid.push({ slot: reference.slot, articleId: Number(value.article), pinnedRevision: pinned ? BigInt(value.pin) : null })
  }
  return valid
})
const canImport = computed(() => !!plan.value && !loading.value && !applying.value && refs.value === mapped.value.length)

function clear() {
  active?.abort()
  active = undefined
  selected.value = undefined
  retry.value = undefined
  plan.value = undefined
  mappings.value = {}
  page.value = 0
  status.value = ''
  error.value = ''
  loading.value = false
}
function begin(event: MouseEvent) {
  opener.value = event.currentTarget instanceof HTMLElement ? event.currentTarget : undefined
  clear()
  open.value = true
}
function close() {
  if (!applying.value && !retry.value) {
    open.value = false
    clear()
  }
}
watch(open, (shown, _, cleanup) => {
  if (shown) return
  let current = true
  cleanup(() => { current = false })
  void nextTick(() => { if (current && !open.value && opener.value?.isConnected) opener.value.focus() })
}, { flush: 'post' })
onScopeDispose(() => { active?.abort(); emit('pending', false) })

async function load(event: Event) {
  if (!(event.target instanceof HTMLInputElement) || applying.value || retry.value) return
  const file = event.target.files?.[0]
  clear()
  if (!file) return
  if (file.size === 0 || file.size > WireLimits.CanvasBundleBytes) {
    error.value = 'author.canvasBundle.sizeError'
    return
  }
  const request = new AbortController()
  active = request
  loading.value = true
  try {
    const bytes = new Uint8Array(await file.arrayBuffer())
    if (request.signal.aborted) return
    const result = await canvasBundle.plan(bytes, request.signal)
    if (request.signal.aborted) return
    selected.value = bytes
    mappings.value = Object.fromEntries(result.references.map(reference => [reference.slot, { article: '', pin: '' }]))
    plan.value = result
    status.value = 'author.canvasBundle.validated'
  } catch (cause) {
    if (request.signal.aborted) return
    if (cause instanceof ApiError && cause.status === 401) emit('expired')
    else error.value = 'author.canvasBundle.invalid'
  } finally {
    if (!request.signal.aborted) loading.value = false
  }
}

async function apply() {
  const bundle = selected.value
  const frozen = plan.value
  if (!bundle || !frozen || applying.value || (!retry.value && !canImport.value)) return
  const command = retry.value ?? { canvasId: crypto.randomUUID(), commandId: crypto.randomUUID(),
    digest: frozen.digest, mappings: mapped.value, bundle }
  const request = new AbortController()
  active = request
  retry.value = command
  applying.value = true
  error.value = ''
  emit('pending', true)
  try {
    const result = await canvasBundle.import(command, request.signal)
    if (request.signal.aborted) return
    applying.value = false
    retry.value = undefined
    emit('pending', false)
    open.value = false
    clear()
    emit('imported', result.id)
  } catch (cause) {
    if (request.signal.aborted) return
    if (cause instanceof ApiError && cause.status === 401) emit('expired')
    if (cause instanceof ApiError && [400, 401, 403, 404, 409, 413].includes(cause.status)) {
      retry.value = undefined
      error.value = 'author.canvasBundle.rejected'
    } else {
      error.value = 'author.canvasBundle.uncertain'
    }
  } finally {
    if (!request.signal.aborted) {
      applying.value = false
      emit('pending', !!retry.value)
    }
  }
}
</script>

<template>
  <FsusButton native-type="button" :disabled="props.disabled" @click="begin">{{ t('author.canvasBundle.open') }}</FsusButton>
  <FsusDialog :open="open" :title="t('author.canvasBundle.title')"
    :show-close="!applying && !retry" :close-on-click-backdrop="!applying && !retry" :close-on-escape="!applying && !retry"
    @update:open="value => { if (!value) close() }">
    <div v-if="open" class="bundle-intake">
      <p class="bundle-explanation">{{ t('author.canvasBundle.explanation') }}</p>
      <div class="bundle-file-picker">
        <input id="canvas-bundle-file" class="bundle-file-input" type="file" accept=".fsuscanvas,application/vnd.fsus.canvas+json" :disabled="applying || !!retry" @change="load" />
        <label for="canvas-bundle-file" class="bundle-file-trigger" :class="{ 'is-disabled': applying || !!retry }">{{ t('author.canvasBundle.file') }}</label>
      </div>
      <p v-if="loading" class="bundle-status" role="status">{{ t('author.canvasBundle.validating') }}</p>
      <p v-if="status" class="bundle-status" role="status">{{ t(status) }}</p>
      <FsusAlert v-if="error" tone="danger" :title="t(error)" :closable="false" show-icon />
      <template v-if="plan">
        <h3 class="bundle-plan-title">{{ plan.title }}</h3>
        <p class="bundle-status">{{ t('author.canvasBundle.summary', { revision: plan.sourceRevision.toString(), nodes: plan.nodeCount, edges: plan.edgeCount }) }}</p>
        <p v-if="refs" class="bundle-status">{{ t('author.canvasBundle.mapped', { mapped: mapped.length, refs }) }}</p>
        <div v-for="reference in shown" :key="reference.slot" class="bundle-reference">
          <label :for="`bundle-article-${reference.slot}`">
            {{ t('author.canvasBundle.article', { slot: reference.slot }) }}
            <span v-if="reference.anchor"> · {{ reference.anchor }}</span>
          </label>
          <FsusInput
            :id="`bundle-article-${reference.slot}`"
            :model-value="mappings[reference.slot].article"
            :disabled="applying || !!retry"
            v-bind="{ inputmode: 'numeric' }"
            @update:model-value="v => mappings[reference.slot].article = String(v)"
          />
          <template v-if="reference.pinned">
            <label :for="`bundle-revision-${reference.slot}`">{{ t('author.canvasBundle.pin', { slot: reference.slot }) }}</label>
            <FsusInput
              :id="`bundle-revision-${reference.slot}`"
              :model-value="mappings[reference.slot].pin"
              :disabled="applying || !!retry"
              v-bind="{ inputmode: 'numeric' }"
              @update:model-value="v => mappings[reference.slot].pin = String(v)"
            />
          </template>
        </div>
        <FsusInlineActions v-if="refs > size" class="bundle-actions">
          <FsusButton :disabled="page === 0" @click="page--">{{ t('author.canvasBundle.previous') }}</FsusButton>
          <FsusButton :disabled="(page + 1) * size >= refs" @click="page++">{{ t('author.canvasBundle.more') }}</FsusButton>
        </FsusInlineActions>
      </template>
      <FsusInlineActions class="bundle-actions">
        <FsusButton :disabled="applying || !!retry" @click="close">{{ t('nav.cancel') }}</FsusButton>
        <FsusButton v-if="plan" variant="primary" :disabled="applying || (!retry && !canImport)" @click="apply">
          {{ t(retry && !applying ? 'author.canvasBundle.retry' : 'author.canvasBundle.create') }}
        </FsusButton>
      </FsusInlineActions>
    </div>
  </FsusDialog>
</template>

<style scoped lang="scss">
@use '../admin-surface' as surface;

.bundle-intake { display: grid; gap: var(--fsus-space-3); }
.bundle-explanation, .bundle-status { margin: 0; font-size: var(--fsus-typography-caption-md-size); color: var(--fsus-color-text-quiet); line-height: 1.5; }
.bundle-plan-title { @include surface.group-title; }
.bundle-file-picker { position: relative; display: inline-flex; align-items: center; }
.bundle-file-input { position: absolute; inset: 0; inline-size: 1px; block-size: 1px; opacity: 0; overflow: hidden; clip-path: inset(50%); }
.bundle-file-trigger { @include surface.action-link; cursor: pointer; }
.bundle-file-picker:has(.bundle-file-input:focus-visible) .bundle-file-trigger { outline: 2px solid var(--fsus-color-action-primary); outline-offset: 2px; }
.bundle-file-trigger.is-disabled { pointer-events: none; opacity: 0.55; }
.bundle-reference { display: grid; gap: var(--fsus-space-2); padding-block: var(--fsus-space-2); border-block-end: 1px solid var(--fsus-color-border-lighter); }
.bundle-reference label { @include surface.field-label; }
.bundle-actions { padding-block-start: var(--fsus-space-2); }
</style>
