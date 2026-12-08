<script setup lang="ts">
import type { InputHTMLAttributes } from 'vue'
import { FsusInput } from '@ozwasyd/fsusui'
import { t } from '../siteLocale'
import { fieldId, fieldInputAttrs, fieldLabel, type SiteConfigField, type SiteConfigFieldControls } from './siteConfigFields'

const props = defineProps<{ fields: readonly SiteConfigField[]; controls: SiteConfigFieldControls }>()

function inputAttrs(field: SiteConfigField) {
  return { id: fieldId('field', field.key), ...fieldInputAttrs(field.key, !!props.controls.error(field.key), {
    ...field,
    hintId: field.hint ? fieldId('hint', field.key) : field.hintId,
  }) } satisfies InputHTMLAttributes
}
</script>

<template>
  <div v-for="field in fields" :key="field.key" class="config-field">
    <label :for="fieldId('field', field.key)">{{ t(fieldLabel(field.key)) + (field.required ? ' ' : '') }}<span v-if="field.required" aria-hidden="true">*</span></label>
    <span v-if="field.hint" :id="fieldId('hint', field.key)" class="config-hint">{{ t(field.hint) }}</span>
    <FsusInput :model-value="controls.values[field.key]" :type="field.type"
      :rows="field.type === 'textarea' ? (field.autosize?.minRows ?? 3) : undefined"
      :placeholder="field.placeholder" :disabled="controls.disabled" :invalid="Boolean(controls.error(field.key))" v-bind="inputAttrs(field)"
      @update:model-value="controls.change(field.key, String($event))" @blur="controls.blur(field.key)" @input="controls.input(field.key)" />
    <p v-if="controls.error(field.key)" :id="fieldId('error', field.key)" class="config-error">{{ controls.error(field.key) }}</p>
  </div>
</template>

<style scoped lang="scss">
@use '../admin-surface' as surface;

.config-field { @include surface.field-stack; }
.config-field label { @include surface.field-label; }
.config-hint { @include surface.field-hint; }
.config-error { @include surface.field-error; }
</style>
