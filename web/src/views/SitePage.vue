<script setup lang="ts">
import { t } from '../siteLocale'
import { computed, ref, shallowRef, watch } from 'vue'
import { RouterLink, useRoute } from 'vue-router'
import { FsusAlert, FsusButton } from '@ozwasyd/fsusui'
import { consumeInitialSitePage, isSitePageSlug, readSitePage, updateSitePageRobots } from '../sitePageEntry'

const route = useRoute()
const slug = computed(() => isSitePageSlug(route.name) ? route.name : undefined)
const title = computed(() => slug.value ? t(`policy.${slug.value}`) : '')
const page = shallowRef<Awaited<ReturnType<typeof readSitePage>>>()
const state = ref<'loading' | 'failed' | 'ready'>('loading')
const retry = ref(0)

watch([slug, retry], async ([value], _, cleanup) => {
  if (!value) {
    page.value = undefined
    state.value = 'loading'
    updateSitePageRobots(false)
    return
  }
  const cached = consumeInitialSitePage(value)
  if (cached) {
    if (cached.ok) {
      page.value = cached.page
      state.value = 'ready'
      updateSitePageRobots(cached.page.configured)
    } else {
      page.value = undefined
      state.value = 'failed'
      updateSitePageRobots(false)
    }
    return
  }
  page.value = undefined
  state.value = 'loading'
  updateSitePageRobots(false)
  const request = new AbortController()
  const timeout = window.setTimeout(() => request.abort('timeout'), 4_000)
  let current = true
  cleanup(() => {
    current = false
    window.clearTimeout(timeout)
    request.abort()
  })
  try {
    const next = await readSitePage(value, request.signal)
    if (request.signal.aborted) return
    page.value = next
    state.value = 'ready'
    updateSitePageRobots(next.configured)
  } catch {
    if (current) state.value = 'failed'
  } finally {
    window.clearTimeout(timeout)
  }
}, { immediate: true })
</script>

<template>
  <article class="reading-column editorial-page article-body" v-bind="{ 'data-fsus-surface': 'reading' }" :aria-busy="state === 'loading'">
    <header class="editorial-rule">
      <h1>{{ title }}</h1>
    </header>
    <p v-if="state === 'loading'" role="status">{{ t('reading.loadingPage') }}</p>
    <section v-else-if="state === 'failed'">
      <FsusAlert :title="t('reading.pageFailed')" tone="danger" :closable="false" :show-icon="false" />
      <FsusButton @click="retry++">{{ t('reading.retry') }}</FsusButton>
      <RouterLink to="/">{{ t('reading.returnHome') }}</RouterLink>
    </section>
    <div v-else-if="page" v-bind="{ class: 'blog-markdown', 'data-site-page-body': '', 'data-state': page.configured ? 'published' : 'unconfigured' }" :lang="page.bodyLanguage" v-html="page.body" />
  </article>
</template>
