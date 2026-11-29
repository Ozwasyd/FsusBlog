<script setup lang="ts">
import { FsusRadioButton, FsusRadioGroup } from '@ozwasyd/fsusui'
import SiteHeaderDropdown from './SiteHeaderDropdown.vue'
import { selectSiteLocale, siteLocale, t } from './siteLocale'

defineProps<{ desktop?: boolean }>()
const options = [
  { value: 'zh-CN', label: '中文' },
  { value: 'en', label: 'EN' },
] as const
function chooseLocale(value: string | number | boolean | undefined) {
  if (typeof value === 'string') selectSiteLocale(value)
}
</script>

<template>
  <SiteHeaderDropdown v-if="desktop" class="site-locale-menu"
    :label="t('nav.language')" :selected="siteLocale" :items="options" @select="selectSiteLocale" />
  <FsusRadioGroup v-else class="public-menu-segment-group public-menu-locale-group"
    size="sm" v-bind="{ 'aria-label': t('nav.language') }" :model-value="siteLocale" @update:model-value="chooseLocale">
    <FsusRadioButton v-for="option in options" :key="option.value" class="public-menu-segment" :value="option.value">
      <span :lang="option.value">{{ option.label }}</span>
    </FsusRadioButton>
  </FsusRadioGroup>
</template>
