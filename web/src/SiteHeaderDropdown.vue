<script setup lang="ts">
import { nextTick, ref, watch } from 'vue'
import { useRoute } from 'vue-router'
import { FsusDropdown, FsusDropdownItem, FsusDropdownMenu } from '@ozwasyd/fsusui'
import { FsusIconArrowDown } from '@ozwasyd/fsusui/icons'

const props = defineProps<{ label: string; selected: string; items: readonly { value: string; label: string }[] }>()
const emit = defineEmits<{ select: [value: string] }>()
const route = useRoute()
const expanded = ref(false)
const trigger = ref<HTMLButtonElement>()
watch(() => route.fullPath, () => { expanded.value = false })
watch(() => props.selected, async () => {
  const restoreFocus = expanded.value
  expanded.value = false
  if (restoreFocus) {
    await nextTick()
    trigger.value?.focus({ preventScroll: true })
  }
})
function select(value: unknown) {
  if (typeof value === 'string') emit('select', value)
}
</script>

<template>
  <div class="site-header-dropdown">
    <FsusDropdown :key="route.fullPath + '/' + selected" trigger="click" placement="bottom-end" @command="select" @visible-change="expanded = $event">
      <button ref="trigger" class="site-header-text-action" type="button" :aria-label="label" aria-haspopup="menu" :aria-expanded="expanded">
        {{ items.find(item => item.value === selected)?.label }}
        <FsusIconArrowDown class="site-header-chevron" decorative />
      </button>
      <template #dropdown>
        <FsusDropdownMenu class="site-header-dropdown-popper">
          <FsusDropdownItem v-for="item in items" :key="item.value" :command="item.value"
            :class="{ 'site-header-current-option': item.value === selected }">{{ item.label }}</FsusDropdownItem>
        </FsusDropdownMenu>
      </template>
    </FsusDropdown>
  </div>
</template>

<style scoped>
.site-header-current-option { font-weight: 600; }
.site-header-chevron { inline-size: .75rem; block-size: .75rem; }
</style>
