<script setup lang="ts">
import type { HTMLAttributes } from 'vue'
import '@fontsource/google-sans/latin-400.css'
import '@fontsource/google-sans/latin-500.css'
import '@fontsource/google-sans/latin-700.css'
import '@ozwasyd/fsusui/styles/tokens.css'
import '@ozwasyd/fsusui/styles/base.css'
import '@ozwasyd/fsusui/styles/core.css'
import '@ozwasyd/fsusui/styles/data-nav.css'
import '../blog.css'
import '../reading-typography.css'
import '../components/article-comments.css'
import '../components/comment-branch.css'
import navigation from '../../../contracts/public-navigation.json' with { type: 'json' }
import { readingText, type PublicMessage } from './locale'
import ReaderPreferences from './ReaderPreferences.vue'

const text = (key: PublicMessage) => readingText('zh-CN', key)
const primary = navigation.map(({ key, href }) => ({ href, label: `nav.${key}` as PublicMessage }))
const policies = ['about', 'privacy', 'guidelines', 'copyright'] as const
</script>

<template>
  <div class="fsus-public-shell blog-public-shell" v-bind="{ 'data-content-flow': 'content-driven', 'data-fsus-article-pilot': '' }">
    <a class="skip-link" href="#page-content" v-bind="{ 'data-reader-text': 'nav.skip' }">{{ text('nav.skip') }}</a>
    <header class="public-initial-header public-header">
      <div class="public-initial-bar">
        <div class="public-initial-brand-nav">
          <a class="public-initial-brand" href="/">
            <span class="site-brand-mark"><span class="site-brand-title" v-bind="{ 'data-reader-site-title': '' }">Fsu's Blog</span></span>
          </a>
          <nav class="public-header-nav" :aria-label="text('nav.primary')" v-bind="{ 'data-reader-label': 'nav.primary' }">
            <a v-for="item in primary" :key="item.href" :href="item.href" v-bind="{ 'data-reader-text': item.label }">{{ text(item.label) }}</a>
          </nav>
        </div>
        <div class="public-initial-actions">
          <button type="button" class="site-header-text-action" aria-expanded="false" aria-controls="public-header-search" v-bind="{ 'data-reader-text': 'nav.search' }">{{ text('nav.search') }}</button>
          <div class="public-header-desktop-actions">
            <ReaderPreferences />
            <a class="site-header-text-action" href="/admin/site" hidden v-bind="{ 'data-reader-admin': '', 'data-reader-text': 'nav.admin' }">{{ text('nav.admin') }}</a>
            <a class="site-header-text-action" href="/user/identity/mfa" hidden v-bind="{ 'data-reader-account': '', 'data-reader-text': 'nav.security' }">{{ text('nav.security') }}</a>
            <a class="site-header-text-action" href="/login" v-bind="{ 'data-reader-guest': '', 'data-reader-text': 'nav.login' }">{{ text('nav.login') }}</a>
          </div>
          <button type="button" class="public-header-menu-trigger site-header-text-action" aria-expanded="false"
            aria-controls="public-header-menu" v-bind="{ 'data-reader-text': 'nav.menu' }">{{ text('nav.menu') }}</button>
        </div>
      </div>
      <form id="public-header-search" class="public-header-search" role="search" action="/search" hidden>
        <input class="public-header-search-field" type="search" name="q" :aria-label="text('nav.search')" v-bind="{ 'data-reader-label': 'nav.search' }">
        <button type="submit" v-bind="{ 'data-reader-text': 'nav.search' }">{{ text('nav.search') }}</button>
        <button type="button" v-bind="{ 'data-reader-close-search': '', 'data-reader-text': 'nav.cancel' }">{{ text('nav.cancel') }}</button>
      </form>
      <nav id="public-header-menu" class="public-header-menu" :aria-label="text('nav.primary')" hidden v-bind="{ 'data-reader-label': 'nav.primary' }">
        <div class="public-menu-links">
          <a v-for="item in primary" :key="item.href" :href="item.href" v-bind="{ 'data-reader-text': item.label }">{{ text(item.label) }}</a>
        </div>
        <div class="public-menu-links public-menu-account-links">
          <a href="/admin/site" hidden v-bind="{ 'data-reader-admin': '', 'data-reader-text': 'nav.admin' }">{{ text('nav.admin') }}</a>
          <a href="/user/identity/mfa" hidden v-bind="{ 'data-reader-account': '', 'data-reader-text': 'nav.security' }">{{ text('nav.security') }}</a>
          <a href="/login" v-bind="{ 'data-reader-guest': '', 'data-reader-text': 'nav.login' }">{{ text('nav.login') }}</a>
        </div>
        <div class="public-menu-preferences">
          <ReaderPreferences mobile />
        </div>
      </nav>
    </header>
    <main class="fsus-public-shell__main" style="max-width:64rem">
      <div id="page-content" tabindex="-1">
        <article class="reading-column editorial-page article-body" v-bind="{ 'data-fsus-surface': 'reading' }">
          <img class="article-cover" :alt="text('reading.cover')" hidden v-bind="{ 'data-reader-label': 'reading.cover', 'data-article-cover': '' }">
          <header class="editorial-rule">
            <span hidden v-bind="{ 'data-fsus-article-neighbors-bootstrap': '' }"><slot name="article-neighbors" /></span>
            <h1><slot name="title" /></h1>
            <div class="article-taxonomy metadata" v-bind="{ 'data-article-taxonomy': '' }">
              <span><span v-bind="{ 'data-reader-text': 'reading.published' } as HTMLAttributes">{{ text('reading.published') }}</span> <time><slot name="date" /></time></span>
              <slot name="taxonomy" />
            </div>
          </header>
          <div class="blog-markdown blog-markdown--article" v-bind="{ 'data-fsus-article-read-body': '' }"><slot name="body" /></div>
          <section :aria-label="text('reading.images')" hidden v-bind="{ 'data-reader-label': 'reading.images', 'data-article-images': '' }"></section>
          <div class="article-image-error" hidden v-bind="{ 'data-article-image-error': '' }">
            <p v-bind="{ 'data-reader-text': 'reading.imagesFailed' } as HTMLAttributes">{{ text('reading.imagesFailed') }}</p>
            <button type="button" v-bind="{ 'data-article-reload-images': '', 'data-reader-text': 'reading.reloadImages' }">{{ text('reading.reloadImages') }}</button>
          </div>
          <nav class="article-neighbors" :aria-label="text('reading.relatedArticles')" hidden v-bind="{ 'data-article-neighbors': '', 'data-reader-label': 'reading.relatedArticles' }">
            <a rel="prev" hidden v-bind="{ 'data-related-role': 'previous' }"><span aria-hidden="true">←</span> <span v-bind="{ 'data-reader-text': 'reading.previousArticle' } as HTMLAttributes">{{ text('reading.previousArticle') }}</span></a>
            <a rel="next" class="article-neighbor--next" hidden v-bind="{ 'data-related-role': 'next' }"><span v-bind="{ 'data-reader-text': 'reading.nextArticle' } as HTMLAttributes">{{ text('reading.nextArticle') }}</span> <span aria-hidden="true">→</span></a>
          </nav>
          <section class="article-comments" aria-labelledby="article-comments-title" v-bind="{ 'data-reader-comments': '' }">
            <h2 id="article-comments-title" class="article-comments-heading" tabindex="-1" v-bind="{ 'data-reader-text': 'comment.heading' }">{{ text('comment.heading') }}</h2>
            <p class="comment-status" role="status" v-bind="{ 'data-comment-status': '' }"></p>
            <ol class="comment-roots" role="list" v-bind="{ 'data-comment-list': '' }"></ol>
            <p class="comment-list-footer">
              <a href="#article-comments-title" class="comment-all-link" hidden v-bind="{ 'data-comment-all': '', 'data-reader-text': 'comment.all' }">{{ text('comment.all') }}</a>
              <button type="button" class="comment-action" hidden v-bind="{ 'data-comment-paging': '' }">{{ text('comment.more') }}</button>
            </p>
            <p class="public-comment-sign-in" hidden v-bind="{ 'data-comment-sign-in': '' }">
              <span class="muted" v-bind="{ 'data-reader-text': 'comment.signInPrompt' }">{{ text('comment.signInPrompt') }}</span>
              <a class="public-comment-sign-in-link" href="/login" v-bind="{ 'data-reader-text': 'comment.signInAction' }">{{ text('comment.signInAction') }}</a>
            </p>
            <button type="button" class="comment-action public-comment-btn" hidden v-bind="{ 'data-comment-write': '', 'data-reader-text': 'comment.leave' }">{{ text('comment.leave') }}</button>
            <button type="button" class="comment-action public-comment-btn" hidden v-bind="{ 'data-comment-anonymous': '', 'data-reader-text': 'comment.anon.open' }">{{ text('comment.anon.open') }}</button>
            <p class="comment-editor-loading" role="status" aria-atomic="true" v-bind="{ 'data-comment-editor-loading': '' }"></p>
            <p class="comment-status" role="alert" hidden v-bind="{ 'data-comment-editor-error': '' }"></p>
            <button type="button" class="comment-action" hidden v-bind="{ 'data-comment-editor-retry': '', 'data-reader-text': 'comment.retry' }">{{ text('comment.retry') }}</button>
            <div class="comment-composer-slot" tabindex="-1" v-bind="{ 'data-comment-editor': '' }"></div>
            <template v-bind="{ 'data-comment-template': '' } as HTMLAttributes">
              <li class="comment-node">
                <article class="comment-article">
                  <header class="comment-byline">
                    <div class="comment-identity">
                      <strong class="comment-author"></strong>
                      <span class="comment-badge" hidden></span>
                      <span class="comment-reply-target" hidden></span>
                      <span class="comment-meta-note" hidden></span>
                    </div>
                    <a class="comment-time-link"><time></time></a>
                  </header>
                  <p class="comment-text"></p>
                  <footer class="comment-actions" hidden></footer>
                  <div class="comment-replies" hidden>
                    <ol class="comment-children" role="list"></ol>
                    <p class="comment-replies-alert" role="alert" hidden></p>
                    <p class="comment-limit-note" role="status" hidden></p>
                  </div>
                </article>
              </li>
            </template>
          </section>
          <span hidden v-bind="{ 'data-fsus-article-coordinate': '' }"><slot name="coordinate" /></span>
          <span hidden v-bind="{ 'data-fsus-editor-prewarm': '' }"><slot name="editor-prewarm" /></span>
          <span hidden v-bind="{ 'data-fsus-article-has-media': '' }"><slot name="published-media" /></span>
        </article>
      </div>
    </main>
    <footer class="fsus-public-shell__footer">
      <div class="reading-column site-footer-shell">
        <div class="site-footer">
          <strong class="site-footer-brand" v-bind="{ 'data-reader-site-title': '' }">Fsu's Blog</strong>
          <a class="site-footer-top" href="#" v-bind="{ 'data-reader-text': 'nav.top' }">{{ text('nav.top') }}</a>
          <p class="site-footer-copyright" v-bind="{ 'data-reader-copyright': '' }"></p>
          <div class="site-footer-links">
            <nav class="site-policy-links" :aria-label="text('nav.policies')" v-bind="{ 'data-reader-label': 'nav.policies' }">
              <a v-for="slug in policies" :key="slug" :href="`/${slug}`" v-bind="{ 'data-reader-text': `policy.${slug}` }">{{ text(`policy.${slug}`) }}</a>
            </nav>
            <div class="site-policy-links site-compliance-links" hidden v-bind="{ 'data-reader-compliance': '', 'data-reader-label': 'nav.compliance' }"></div>
          </div>
        </div>
      </div>
    </footer>
  </div>
</template>

<style scoped>
[data-fsus-article-pilot] :deep([hidden]) { display: none !important; }
button:not(.site-header-text-action), select, input { font: inherit; }
.comment-editor-loading { margin: 0; }
.comment-editor-loading:not(:empty) {
  display: flex;
  align-items: center;
  gap: .55rem;
  min-block-size: 2rem;
  color: var(--fsus-color-text-muted);
}
@media (prefers-reduced-motion: no-preference) {
  .comment-editor-loading:not(:empty) { animation: comment-loading-in 150ms ease-out; }
  .comment-editor-loading:not(:empty)::before {
    content: '';
    inline-size: .75rem;
    block-size: .75rem;
    border: 2px solid currentColor;
    border-inline-end-color: transparent;
    border-radius: 50%;
    animation: comment-loading-turn 800ms linear infinite;
  }
}
@keyframes comment-loading-in { from { opacity: .65; } to { opacity: 1; } }
@keyframes comment-loading-turn { to { transform: rotate(1turn); } }
.comment-action {
  padding: .35rem .55rem;
  min-block-size: 32px;
  border: 0;
  background: transparent;
  color: var(--fsus-color-text-muted);
}
button { cursor: pointer; }
button:focus-visible, select:focus-visible, input:focus-visible {
  outline: 2px solid var(--fsus-color-action-primary);
  outline-offset: 2px;
}
.article-neighbors { display: flex; gap: 1rem; margin-block: 1rem .5rem; }
.article-neighbors a {
  display: inline-flex;
  align-items: center;
  gap: .4rem;
  min-block-size: 44px;
  color: var(--fsus-color-text-muted);
  font-size: .875rem;
  text-decoration: none;
}
.article-neighbor--next { margin-inline-start: auto; }
.article-image-error { margin-block: 2rem; }
</style>
