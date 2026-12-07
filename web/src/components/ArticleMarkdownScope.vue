<script setup lang="ts">
import { onScopeDispose } from 'vue'
import { provideFsusRenderPipelineContext } from '@ozwasyd/fsusui/render-pipeline'

// Keep every published block in document order for reading, links and printing.
const reading = provideFsusRenderPipelineContext()
onScopeDispose(reading.registerStrategyResolver(() => 'sync'))
</script>

<template><slot /></template>
