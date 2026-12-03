<script setup>
import '../blog.css'
import '../reading-typography.css'
</script>

<template>
  <div class="public-initial">
    <main id="page-content" tabindex="-1" data-fsus-public-content data-content-flow="content-driven">
      <article class="reading-column editorial-page article-body" data-fsus-surface="reading">
        <header class="editorial-rule">
          <h1><slot name="title" /></h1>
          <div class="article-taxonomy metadata">
            <time><slot name="date" /></time>
          </div>
        </header>
        <div class="blog-markdown blog-markdown--article" data-fsus-article-read-body><slot name="body" /></div>
        <span hidden data-fsus-article-coordinate><slot name="coordinate" /></span>
      </article>
    </main>
  </div>
</template>
