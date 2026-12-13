<script setup lang="ts">
import { computed, onBeforeUnmount, ref, watch } from 'vue'
import { FsusAlert, FsusButton, FsusSettingsSection, FsusTag } from '@ozwasyd/fsusui'
import { decodeBackdropPack } from '../../contracts/article-backdrop'
import { draftBackdrop } from '../../contracts/article-backdrop-client'
import { ApiError } from '../../contracts/client'
import { t } from '../siteLocale'

const props = defineProps<{
  articleId: number
  revision: bigint
  credential?: string
  canChange: boolean
  inspectorReady: boolean
  refreshToken?: number
}>()

const emit = defineEmits<{ openDarkroom: [] }>()

const loading = ref(false)
const error = ref('')
const bakedBytes = ref(0)
const hasBackdrop = ref(false)
const tone = ref<'neutral' | 'academic-blue'>('neutral')

let loadTask = new AbortController()

const statusLabel = computed(() =>
  hasBackdrop.value
    ? t('author.articleBackdrop.statusActive', { bytes: bakedBytes.value })
    : t('author.articleBackdrop.statusEmpty'),
)

const toneLabel = computed(() =>
  tone.value === 'academic-blue'
    ? t('author.articleBackdrop.toneBlue')
    : t('author.articleBackdrop.toneNeutral'),
)

async function fetchStatus() {
  loadTask.abort()
  const task = loadTask = new AbortController()
  const signal = task.signal
  error.value = ''

  if (!props.inspectorReady || !props.credential || props.articleId <= 0) {
    if (props.articleId <= 0) {
      hasBackdrop.value = false
      bakedBytes.value = 0
    }
    return
  }

  loading.value = true
  try {
    const state = await draftBackdrop(props.articleId, props.revision, props.credential, signal)
    if (signal.aborted) return
    hasBackdrop.value = state.enabled && state.bakedPack.byteLength > 0
    bakedBytes.value = state.bakedPack.byteLength
    if (hasBackdrop.value) {
      try {
        tone.value = decodeBackdropPack(state.bakedPack).tone
      } catch {
        tone.value = 'neutral'
      }
    }
  } catch (reason) {
    if (signal.aborted) return
    if (reason instanceof ApiError && reason.status === 404) {
      hasBackdrop.value = false
      bakedBytes.value = 0
    } else {
      error.value = t('author.articleBackdrop.loadFailed')
    }
  } finally {
    if (loadTask === task) loading.value = false
  }
}

watch(
  () => [props.articleId, props.revision, props.credential, props.inspectorReady, props.refreshToken] as const,
  () => { void fetchStatus() },
  { immediate: true },
)

onBeforeUnmount(() => {
  loadTask.abort()
})
</script>

<template>
  <FsusSettingsSection class="article-backdrop-section">
    <div class="article-backdrop-section__head">
      <h3 class="inspector-section-title">{{ t('author.articleBackdrop.sectionTitle') }}</h3>
      <FsusTag size="sm" :tone="hasBackdrop ? 'info' : 'neutral'">{{ statusLabel }}</FsusTag>
    </div>
    <p v-if="hasBackdrop" class="article-backdrop-section__meta">{{ toneLabel }}</p>
    <FsusAlert v-if="error" :title="error" tone="danger" :closable="false" :show-icon="false" />
    <div class="article-backdrop-section__actions">
      <FsusButton
        size="sm"
        native-type="button"
        :loading="loading"
        :disabled="!canChange"
        @click="emit('openDarkroom')"
      >
        {{ t('author.articleBackdrop.openDarkroom') }}
      </FsusButton>
    </div>
  </FsusSettingsSection>
</template>

<style scoped>
.article-backdrop-section { display: grid; gap: var(--fsus-space-2); min-inline-size: 0; }
.article-backdrop-section__head { display: flex; align-items: center; justify-content: space-between; gap: var(--fsus-space-2); }
.article-backdrop-section__meta { margin: 0; font-size: var(--fsus-typography-caption-md-size); color: var(--fsus-color-text-muted); }
.article-backdrop-section__actions { display: flex; flex-wrap: wrap; gap: var(--fsus-space-2); }
</style>
