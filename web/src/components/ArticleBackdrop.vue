<script setup lang="ts">
import { computed, onBeforeUnmount, onMounted, ref } from 'vue'
import { decodeBackdropPack, type DecodedBackdropPack } from '../../contracts/article-backdrop'

const props = defineProps<{
  pack: Uint8Array | null | undefined
  decoded?: DecodedBackdropPack | null
  hasCover?: boolean
  previewMode?: 'desktop' | 'mobile'
}>()

const narrowViewport = ref(false)
let mediaQuery: MediaQueryList | undefined

const syncViewport = () => {
  narrowViewport.value = mediaQuery?.matches ?? false
}

onMounted(() => {
  if (props.previewMode) return
  mediaQuery = window.matchMedia('(max-width: 960px)')
  syncViewport()
  mediaQuery.addEventListener('change', syncViewport)
})

onBeforeUnmount(() => {
  mediaQuery?.removeEventListener('change', syncViewport)
})

const decoded = computed<DecodedBackdropPack | null>(() => {
  if (props.decoded) return props.decoded
  if (!props.pack || props.pack.byteLength === 0) return null
  try {
    return decodeBackdropPack(props.pack)
  } catch {
    return null
  }
})

const activeViewBox = computed(() => {
  const value = decoded.value
  if (!value) return '0 0 1600 1000'
  const mobile = props.previewMode ? props.previewMode === 'mobile' : narrowViewport.value
  return mobile ? value.mobileViewBoxAttr : '0 0 1600 1000'
})
</script>

<template>
  <div
    v-if="decoded"
    class="article-backdrop"
    v-bind="{
      'data-fsus-article-backdrop': '',
      'data-backdrop-tone': decoded.tone,
      'data-has-cover': hasCover ? '1' : '0',
      ...(previewMode ? { 'data-preview-mode': previewMode } : {}),
    }"
    :style="{ '--fsusblog-backdrop-intensity': decoded.intensityCss }"
    aria-hidden="true"
  >
    <svg
      class="article-backdrop__svg"
      :viewBox="activeViewBox"
      v-bind="{
        'data-desktop-viewbox': '0 0 1600 1000',
        'data-mobile-viewbox': decoded.mobileViewBoxAttr,
      }"
      preserveAspectRatio="xMidYMid slice"
      fill="none"
      stroke="currentColor"
      stroke-width="1"
      focusable="false"
    >
      <path
        v-for="(path, index) in decoded.paths"
        :key="index"
        :d="path.d"
        vector-effect="non-scaling-stroke"
        stroke-linecap="butt"
        stroke-linejoin="miter"
        :stroke-opacity="path.strokeOpacity ?? undefined"
      />
    </svg>
  </div>
</template>
