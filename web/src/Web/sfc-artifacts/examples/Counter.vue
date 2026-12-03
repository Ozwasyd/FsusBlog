<script setup>
import { ref } from 'vue'
const props = defineProps({ initial: { type: Number, required: true } })
const count = ref(props.initial)
</script>

<template>
  <button class="counter" type="button" @click="count++">{{ count }}</button>
</template>

<style scoped>
.counter { min-block-size: 44px; }
</style>
