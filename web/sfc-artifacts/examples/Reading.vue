<script setup>
defineProps({ eyebrow: { type: String, required: true } })
</script>

<template>
  <article>
    <p>{{ eyebrow }}</p>
    <h1><slot name="title" /></h1>
    <div><slot name="body" /></div>
  </article>
</template>

<style scoped>
article { max-inline-size: 65ch; }
</style>
