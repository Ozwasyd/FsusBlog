<script setup lang="ts">
import { t } from '../siteLocale'
import { computed, ref, watch } from 'vue'
import { FsusAlert, FsusButton, FsusCheckbox, FsusInput, FsusSelect, FsusFormItem } from '@ozwasyd/fsusui'
import { draftRights, type RightsEdit } from '../../../Contracts/article-rights'

const props = defineProps<{ articleId: number; revision: bigint; canChange: boolean }>()
const emit = defineEmits<{ save: [policy: RightsEdit] }>()
const licenses = ['all-rights-reserved', 'CC-BY-4.0', 'CC-BY-SA-4.0', 'CC-BY-NC-4.0', 'CC0-1.0']
const policies = ['append-attribution', 'excerpt-only', 'disabled']
const open = ref(false)
const policy = ref<RightsEdit>()
const present = ref(false)
const error = ref('')
const year = ref('')
const excerpt = ref('')
const valid = computed(() => !!policy.value && (!year.value || /^[1-9]\d{3}$/.test(year.value)) &&
  /^\d{1,5}$/.test(excerpt.value) && Number(excerpt.value) <= 10000)

watch(() => [props.articleId, props.revision, open.value] as const, async ([id, revision, visible], _, cleanup) => {
  const stop = new AbortController()
  cleanup(() => stop.abort())
  policy.value = undefined
  error.value = ''
  present.value = false
  if (!visible) return
  try {
    const result = await draftRights(id, revision, stop.signal)
    if (stop.signal.aborted) return
    present.value = result.present
    policy.value = {
      enabled: result.present ? result.enabled : true,
      licenseType: result.licenseType || licenses[0],
      copyrightHolder: result.copyrightHolder,
      copyrightYear: result.copyrightYear,
      rightsStatement: result.rightsStatement,
      attributionTemplate: result.attributionTemplate,
      copyPolicy: result.copyPolicy || policies[0],
      maxExcerptChars: result.maxExcerptChars,
      allowCodeCopy: result.present ? result.allowCodeCopy : true,
      showPublicBadge: result.present ? result.showPublicBadge : true,
      proofBindingEnabled: result.proofBindingEnabled,
    }
    year.value = result.copyrightYear ? String(result.copyrightYear) : ''
    excerpt.value = result.present ? String(result.maxExcerptChars) : '300'
  } catch {
    if (!stop.signal.aborted) error.value = t('author.articleRights.could.not.load.this.revision.s.rights.policy.reopen')
  }
}, { flush: 'sync' })

function toggle(event: Event) {
  open.value = (event.currentTarget as HTMLDetailsElement).open
}

function save() {
  if (!policy.value || !valid.value || !props.canChange) return
  emit('save', {
    ...policy.value, copyrightHolder: policy.value.copyrightHolder.trim(),
    rightsStatement: policy.value.rightsStatement.trim(), attributionTemplate: policy.value.attributionTemplate.trim(),
    copyrightYear: Number(year.value), maxExcerptChars: Number(excerpt.value),
  })
}
</script>

<template>
  <details @toggle="toggle">
    <summary>{{ t('author.articleRights.publication.rights') }}</summary>
    <FsusAlert :show-icon="false" v-if="error" :title="error" :closable="false" tone="danger" />
    <p v-else-if="open && !policy" class="rights-status" role="status">{{ t('author.articleRights.loading.rights') }}</p>
    <div v-if="policy" class="rights-fields">
      <p v-if="!present" class="rights-note">{{ t('author.articleRights.this.revision.has.no.stored.rights.policy.save') }}</p>
      <FsusCheckbox :model-value="policy.enabled" :disabled="!canChange" @update:model-value="policy.enabled = $event === true">{{ t('author.articleRights.enable.rights.notice') }}</FsusCheckbox>
      <div class="rights-field">
        <label for="draft-rights-license">{{ t('author.articleRights.license') }}</label>
        <FsusSelect v-model="policy.licenseType" :disabled="!canChange" :options="licenses.map(value => ({ value, label: value }))"
          v-bind="{ id: 'draft-rights-license', 'aria-label': t('author.articleRights.license') }" />
      </div>
      <FsusFormItem :label="t('author.articleRights.copyright.holder')">
        <FsusInput :model-value="policy.copyrightHolder" @update:model-value="policy.copyrightHolder = String($event)" :disabled="!canChange" />
      </FsusFormItem>
      <FsusFormItem :label="t('author.articleRights.copyright.year')">
        <FsusInput :model-value="year" @update:model-value="year = String($event)" :disabled="!canChange" />
      </FsusFormItem>
      <FsusFormItem :label="t('author.articleRights.rights.statement')">
        <FsusInput :model-value="policy.rightsStatement" @update:model-value="policy.rightsStatement = String($event)" type="textarea" :disabled="!canChange" />
      </FsusFormItem>
      <FsusFormItem :label="t('author.articleRights.attribution.template')">
        <FsusInput :model-value="policy.attributionTemplate" @update:model-value="policy.attributionTemplate = String($event)" type="textarea" :disabled="!canChange" />
      </FsusFormItem>
      <div class="rights-field">
        <label for="draft-rights-copy">{{ t('author.articleRights.copy.policy') }}</label>
        <FsusSelect v-model="policy.copyPolicy" :disabled="!canChange" :options="policies.map(value => ({ value, label: value }))"
          v-bind="{ id: 'draft-rights-copy', 'aria-label': t('author.articleRights.copy.policy') }" />
      </div>
      <FsusFormItem :label="t('author.articleRights.maximum.excerpt.characters')">
        <FsusInput :model-value="excerpt" @update:model-value="excerpt = String($event)" :disabled="!canChange" />
      </FsusFormItem>
      <div class="rights-toggles">
        <FsusCheckbox :model-value="policy.allowCodeCopy" :disabled="!canChange"
          @update:model-value="policy.allowCodeCopy = $event === true">{{ t('author.articleRights.allow.code.copy.controls') }}</FsusCheckbox>
        <FsusCheckbox :model-value="policy.showPublicBadge" :disabled="!canChange"
          @update:model-value="policy.showPublicBadge = $event === true">{{ t('author.articleRights.show.the.public.rights.notice') }}</FsusCheckbox>
        <FsusCheckbox :model-value="policy.proofBindingEnabled" :disabled="!canChange"
          @update:model-value="policy.proofBindingEnabled = $event === true">{{ t('author.articleRights.request.proof.binding') }}</FsusCheckbox>
      </div>
      <div class="rights-actions">
        <FsusButton size="sm" :disabled="!canChange || !valid" @click="save">{{ t('author.articleRights.save.publication.rights') }}</FsusButton>
      </div>
    </div>
  </details>
</template>

<style scoped>
summary { cursor: pointer; }
.rights-status, .rights-note { margin: 0; font-size: var(--fsus-typography-caption-md-size); line-height: 1.5; color: var(--fsus-color-text-muted); }
.rights-status { padding-block-start: var(--fsus-space-2); }
.rights-fields { display: grid; gap: var(--fsus-space-3); padding-block-start: var(--fsus-space-2); }
.rights-field { display: grid; gap: var(--fsus-space-1); min-inline-size: 0; }
.rights-toggles { display: grid; gap: var(--fsus-space-2); padding-block-start: var(--fsus-space-1); }
.rights-actions { display: flex; flex-wrap: wrap; gap: var(--fsus-space-2); padding-block-start: var(--fsus-space-1); }
</style>
