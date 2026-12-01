<script setup lang="ts">
import { t } from '../siteLocale'
import { computed, ref, shallowRef, watch } from 'vue'
import { FsusAlert, FsusButton, FsusInput, FsusFormItem } from '@ozwasyd/fsusui'
import { ApiError } from '../../../Contracts/aeds'
import { readArticleSchedule, type ArticleSchedule } from '../../../Contracts/article-schedule'

const props = defineProps<{ articleId: number; revision: bigint; canChange: boolean }>()
const emit = defineEmits<{ schedule: [due: bigint] }>()
const current = shallowRef<ArticleSchedule>()
const due = ref('')
const failure = ref('')
const open = ref(false)
const attempt = ref(0)
const input = computed(() => {
  if (!/^\d{4}-\d\d-\d\dT\d\d:\d\d:\d\d(?:\.\d{3})?Z$/.test(due.value)) return 0n
  const millis = Date.parse(due.value)
  if (!Number.isFinite(millis) || millis <= 0) return 0n
  const canonical = new Date(millis).toISOString()
  return canonical === due.value || canonical.replace('.000Z', 'Z') === due.value ? BigInt(millis) : 0n
})

watch(() => [props.articleId, props.revision, open.value, attempt.value] as const, async ([id, revision, showing], _, cleanup) => {
  const controller = new AbortController()
  cleanup(() => controller.abort())
  current.value = undefined
  due.value = ''
  failure.value = ''
  if (!showing) return
  try {
    const state = await readArticleSchedule(id, revision, controller.signal)
    if (controller.signal.aborted) return
    current.value = state
    if (state.dueUnixMs) due.value = new Date(Number(state.dueUnixMs)).toISOString().replace('.000Z', 'Z')
  } catch (error) {
    if (controller.signal.aborted) return
    failure.value = error instanceof ApiError && error.status === 409
      ? t('author.articleSchedule.load.the.current.draft.to.see.its.schedule')
      : t('author.articleSchedule.could.not.load.the.schedule.reopen.the.panel.to')
  }
}, { flush: 'sync' })

function toggle(event: Event) {
  open.value = (event.currentTarget as HTMLDetailsElement).open
}
</script>

<template>
  <details class="article-schedule" @toggle="toggle">
    <summary>{{ t('author.articleSchedule.scheduled.publication') }}</summary>
    <div class="schedule-fields">
      <FsusAlert :show-icon="false" v-if="failure" tone="danger" :closable="false" :title="failure" />
      <p v-else-if="open && !current" class="schedule-status" role="status">{{ t('author.articleSchedule.loading.schedule') }}</p>
      <template v-if="current">
        <p v-if="current.dueUnixMs" class="schedule-note">
          {{ t('author.articleSchedule.scheduled.for.editing.and.saving.the.draft.clears', { p0: String(new Date(Number(current.dueUnixMs)).toISOString()) }) }}
        </p>
        <FsusFormItem :label="t('author.articleSchedule.publish.at.utc')">
          <FsusInput :model-value="due" @update:model-value="due = String($event)" placeholder="2027-01-30T12:00:00Z" :disabled="!canChange" />
        </FsusFormItem>
        <div class="schedule-actions">
          <FsusButton size="sm" :disabled="!canChange || !input || input === current.dueUnixMs" @click="emit('schedule', input)">
            {{ current.dueUnixMs ? t('author.articleSchedule.reschedule.publication') : t('author.articleSchedule.schedule.publication') }}
          </FsusButton>
          <FsusButton variant="ghost" v-if="current.dueUnixMs" size="sm" :disabled="!canChange" @click="emit('schedule', 0n)">{{ t('author.articleSchedule.cancel.schedule') }}</FsusButton>
          <FsusButton variant="ghost" v-if="current.dueUnixMs" size="sm" @click="attempt++">{{ t('author.articleSchedule.refresh.schedule') }}</FsusButton>
        </div>
      </template>
    </div>
  </details>
</template>

<style scoped>
.article-schedule summary { cursor: pointer; }
.schedule-fields { display: grid; gap: var(--fsus-space-3); padding-block-start: var(--fsus-space-2); }
.schedule-status, .schedule-note { margin: 0; font-size: var(--fsus-typography-caption-md-size); line-height: 1.5; color: var(--fsus-color-text-muted); }
.schedule-actions { display: flex; flex-wrap: wrap; gap: var(--fsus-space-2); }
</style>
