<script setup lang="ts">
import { siteLocale, t } from '../siteLocale'
import { computed, ref, shallowRef, useId, watch } from 'vue'
import { FsusAlert, FsusButton } from '@ozwasyd/fsusui'
import { ApiError } from '../../contracts/aeds'
import { readArticleSchedule, type ArticleSchedule } from '../../contracts/article-schedule'
import {
  formatLocalDateTimeInput,
  getMediumShortDateTimeFormatter,
  localTimeZoneLabel,
  parseLocalDateTimeInput,
  toUtcIsoString,
} from '../dateFormatCache'

const props = defineProps<{ articleId: number; revision: bigint; canChange: boolean }>()
const emit = defineEmits<{ schedule: [due: bigint] }>()
const current = shallowRef<ArticleSchedule>()
const due = ref('')
const failure = ref('')
const open = ref(false)
const attempt = ref(0)
const inputId = useId()
const helpId = useId()

const input = computed(() => parseLocalDateTimeInput(due.value))
const timeZone = computed(() => {
  const refMs = input.value > 0n ? Number(input.value) : (current.value?.dueUnixMs ? Number(current.value.dueUnixMs) : Date.now())
  return localTimeZoneLabel(refMs)
})
const utcPreview = computed(() => (input.value > 0n ? toUtcIsoString(Number(input.value)).replace('.000Z', 'Z') : ''))
const scheduledDisplay = computed(() => {
  if (!current.value?.dueUnixMs) return ''
  const ms = Number(current.value.dueUnixMs)
  const localText = getMediumShortDateTimeFormatter(siteLocale.value).format(ms)
  const utcText = toUtcIsoString(ms).replace('.000Z', 'Z')
  return `${localText} (${utcText})`
})
const hasInvalidInput = computed(() => due.value.trim().length > 0 && input.value === 0n)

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
    if (state.dueUnixMs) due.value = formatLocalDateTimeInput(Number(state.dueUnixMs))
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
          {{ t('author.articleSchedule.scheduled.for.editing.and.saving.the.draft.clears', { p0: scheduledDisplay }) }}
        </p>
        <div class="schedule-field">
          <label :for="inputId" class="schedule-label">{{ t('author.articleSchedule.publish.at.local') }}</label>
          <input
            :id="inputId"
            v-model="due"
            name="scheduleDueLocal"
            type="datetime-local"
            step="1"
            class="schedule-datetime-input"
            :disabled="!canChange"
            :aria-describedby="helpId"
            :aria-invalid="hasInvalidInput ? 'true' : undefined"
          >
          <p :id="helpId" class="schedule-note">
            {{ utcPreview
              ? t('author.articleSchedule.timezone.hint', { tz: timeZone, utc: utcPreview })
              : t('author.articleSchedule.invalid.local', { tz: timeZone }) }}
          </p>
        </div>
        <div class="schedule-actions">
          <FsusButton native-type="button" size="sm" :disabled="!canChange || !input || input === current.dueUnixMs" @click="emit('schedule', input)">
            {{ current.dueUnixMs ? t('author.articleSchedule.reschedule.publication') : t('author.articleSchedule.schedule.publication') }}
          </FsusButton>
          <FsusButton native-type="button" variant="ghost" v-if="current.dueUnixMs" size="sm" :disabled="!canChange" @click="emit('schedule', 0n)">{{ t('author.articleSchedule.cancel.schedule') }}</FsusButton>
          <FsusButton native-type="button" variant="ghost" size="sm" @click="attempt++">{{ t('author.articleSchedule.refresh.schedule') }}</FsusButton>
        </div>
      </template>
    </div>
  </details>
</template>

<style scoped>
.article-schedule summary { cursor: pointer; }
.schedule-fields { display: grid; gap: var(--fsus-space-3); padding-block-start: var(--fsus-space-2); }
.schedule-field { display: grid; gap: var(--fsus-space-2); }
.schedule-label { font-size: var(--fsus-typography-body-md-size); font-weight: var(--fsus-typography-weight-medium); color: var(--fsus-color-text-primary); }
.schedule-status, .schedule-note { margin: 0; font-size: var(--fsus-typography-caption-md-size); line-height: 1.5; color: var(--fsus-color-text-muted); }
.schedule-datetime-input {
  inline-size: 100%;
  min-block-size: var(--fsus-control-height, 2.5rem);
  padding-inline: var(--fsus-space-3);
  padding-block: var(--fsus-space-2);
  border: var(--fsus-border-control-width) solid var(--fsus-color-border-subtle);
  border-radius: var(--fsus-radius-control);
  background: var(--fsus-color-surface-base);
  color: var(--fsus-color-text-primary);
  color-scheme: inherit;
  font: inherit;
  font-size: max(1rem, 1em);
  font-variant-numeric: tabular-nums;
  box-sizing: border-box;
}
.schedule-datetime-input[aria-invalid="true"] {
  border-color: var(--fsus-state-invalid-border);
}
.schedule-datetime-input:focus-visible {
  outline: var(--fsus-focus-ring-width) solid var(--fsus-color-focus-ring);
  outline-offset: 2px;
}
.schedule-datetime-input:disabled {
  background: var(--fsus-disabled-bg);
  border-color: var(--fsus-disabled-border);
  color: var(--fsus-disabled-text);
  cursor: not-allowed;
}
.schedule-actions { display: flex; flex-wrap: wrap; gap: var(--fsus-space-2); }
</style>
