<script setup lang="ts">
import type { InputHTMLAttributes } from 'vue'
import { FsusFormItem, FsusInput } from '@ozwasyd/fsusui'
import { t } from '../siteLocale'
import { fieldId, fieldInputAttrs, fieldLabel, type SiteConfigField, type SiteConfigFieldControls } from './siteConfigFields'

const props = defineProps<{ fields: readonly SiteConfigField[]; controls: SiteConfigFieldControls }>()

function inputAttrs(field: SiteConfigField) {
  return { id: fieldId('field', field.key), ...fieldInputAttrs(field.key, !!props.controls.error(field.key), {
    ...field,
    hintId: field.hint ? fieldId('hint', field.key) : field.hintId,
  }) } satisfies InputHTMLAttributes
}

function input(field: SiteConfigField, event: Event) {
  props.controls.change(field.key, (event.target as HTMLInputElement | HTMLTextAreaElement).value)
  props.controls.input(field.key)
}
</script>

<template>
  <FsusFormItem v-for="field in fields" :key="field.key" class="config-field">
    <label :for="fieldId('field', field.key)">{{ t(fieldLabel(field.key)) + (field.required ? ' ' : '') }}<span v-if="field.required" aria-hidden="true">*</span></label>
    <span v-if="field.hint" :id="fieldId('hint', field.key)" class="config-hint">{{ t(field.hint) }}</span>
    <textarea v-if="field.type === 'textarea' && field.autosize" class="auth-native-textarea" :value="controls.values[field.key]"
      :placeholder="field.placeholder" :rows="field.autosize?.minRows ?? 3" :disabled="controls.disabled" v-bind="inputAttrs(field)"
      :style="field.autosize ? { fieldSizing: 'content', maxBlockSize: `calc(${field.autosize.maxRows} * 1lh + var(--fsus-space-4))`, overflow: 'auto' } : undefined"
      @blur="controls.blur(field.key)" @input="input(field, $event)" />
    <FsusInput v-else :model-value="controls.values[field.key]" :type="field.type"
      :placeholder="field.placeholder" :disabled="controls.disabled" v-bind="inputAttrs(field)"
      @update:model-value="controls.change(field.key, String($event))" @blur="controls.blur(field.key)" @input="controls.input(field.key)" />
    <p v-if="controls.error(field.key)" :id="fieldId('error', field.key)" class="config-error">{{ controls.error(field.key) }}</p>
  </FsusFormItem>
</template>
