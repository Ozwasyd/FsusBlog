<script setup lang="ts">
import { readingText, type PublicMessage } from './locale'

defineProps<{ mobile?: boolean }>()
const text = (key: PublicMessage) => readingText('zh-CN', key)
const groups = [
  { name: 'locale', label: 'nav.language', selected: 'zh-CN', items: [
    { value: 'zh-CN', label: '中文' }, { value: 'en', label: 'EN' },
  ] },
  { name: 'theme', label: 'theme.label', selected: 'system', items: [
    { value: 'light', label: text('theme.light'), key: 'theme.light' },
    { value: 'dark', label: text('theme.dark'), key: 'theme.dark' },
    { value: 'system', label: text('theme.system'), key: 'theme.system' },
  ] },
] as const
</script>

<template>
  <div v-if="mobile" class="site-mobile-preferences">
    <div v-for="group in groups" :key="group.name" class="public-menu-segment-group" role="radiogroup" :aria-label="text(group.label)"
      v-bind="{ 'data-reader-label': group.label, 'data-reader-preference': group.name }">
      <label v-for="item in group.items" :key="item.value" class="public-menu-segment reader-preference-segment">
        <input type="radio" :name="`site-${group.name}`" :value="item.value" :checked="item.value === group.selected">
        <span v-bind="{ 'data-reader-text': 'key' in item ? item.key : undefined } as import('vue').HTMLAttributes">{{ item.label }}</span>
      </label>
    </div>
  </div>
  <template v-else>
    <div v-for="group in groups" :key="group.name" class="site-header-dropdown"
      v-bind="{ 'data-reader-preference': group.name }">
      <button class="site-header-text-action" type="button" :aria-label="text(group.label)" aria-haspopup="menu" aria-expanded="false"
        :aria-controls="`reader-${group.name}-menu`" v-bind="{ 'data-reader-label': group.label }">
        <span class="reader-preference-value">{{ group.items.find(item => item.value === group.selected)?.label }}</span>
        <span class="reader-preference-chevron" aria-hidden="true"></span>
      </button>
      <div :id="`reader-${group.name}-menu`" class="reader-preference-menu" role="menu" :aria-label="text(group.label)"
        hidden v-bind="{ 'data-reader-label': group.label }">
        <button v-for="item in group.items" :key="item.value" type="button" class="reader-preference-item" role="menuitemradio" tabindex="-1"
          :aria-checked="item.value === group.selected"
          v-bind="{ 'data-reader-option': item.value, 'data-reader-text': 'key' in item ? item.key : undefined }">{{ item.label }}</button>
      </div>
    </div>
  </template>
</template>

<style scoped>
.site-header-dropdown { position: relative; }
.reader-preference-chevron {
  display: grid;
  place-items: center;
  inline-size: .75rem;
  block-size: .75rem;
}
.reader-preference-chevron::before {
  content: '';
  inline-size: .4rem;
  block-size: .4rem;
  border: solid currentColor;
  border-width: 0 1px 1px 0;
  transform: translateY(-.1rem) rotate(45deg);
}
.reader-preference-menu {
  position: absolute; z-index: 1; inset: calc(100% + .25rem) 0 auto auto;
  min-inline-size: 8rem; padding: .25rem; background: var(--fsus-paper);
  border: 1px solid var(--fsus-border); border-radius: var(--fsus-radius-control);
  box-shadow: var(--fsus-shadow-md);
}
.reader-preference-item {
  display: block; inline-size: 100%; min-block-size: 2.25rem; text-align: start;
  border: 0; border-radius: var(--fsus-radius-control); background: transparent;
  color: var(--fsus-color-text-primary); padding-inline: .65rem;
}
.reader-preference-item[aria-checked='true'] { font-weight: 600; }
.reader-preference-item:is(:hover, :focus-visible) { background: var(--fsus-color-fill-light); }
.site-mobile-preferences { display: grid; grid-template-columns: minmax(0, 1fr); gap: .5rem; }
.reader-preference-segment {
  display: grid; place-items: center; position: relative; cursor: pointer;
  border: 1px solid var(--fsus-border); color: var(--fsus-color-text-muted);
  font-size: .875rem;
}
.reader-preference-segment + .reader-preference-segment { border-inline-start: 0; }
.reader-preference-segment:first-child { border-start-start-radius: var(--fsus-radius-control); border-end-start-radius: var(--fsus-radius-control); }
.reader-preference-segment:last-child { border-start-end-radius: var(--fsus-radius-control); border-end-end-radius: var(--fsus-radius-control); }
.reader-preference-segment:has(:checked) { background: var(--fsus-color-fill-light); color: var(--fsus-color-text-primary); }
.reader-preference-segment:has(:focus-visible) { outline: 2px solid var(--fsus-color-action-primary); outline-offset: 2px; }
.reader-preference-segment input { position: absolute; opacity: 0; inline-size: 1px; block-size: 1px; }
</style>
