import { createApp, h, nextTick, ref } from 'vue'
import { createMemoryHistory, createRouter } from 'vue-router'
import '@ozwasyd/fsusui/styles/forms.css'
import '@ozwasyd/fsusui/styles/overlays.css'
import { FsusConfigProvider } from '@ozwasyd/fsusui'
import { en, zhCN } from '@ozwasyd/fsusui/locale'
import ArticleComments from '../components/ArticleComments.vue'
import { refreshSession } from '../session'
import { siteLocale, t } from '../siteLocale'
import type { EditorOptions, MountedEditor } from './comment-editor-contract'

export async function mount(host: HTMLElement, options: EditorOptions): Promise<MountedEditor> {
  const writeEnabled = ref(options.writeEnabled)
  const controls = ref<InstanceType<typeof ArticleComments>>()
  const empty = { render: () => null }
  const router = createRouter({
    history: createMemoryHistory(),
    routes: [
      { path: '/article/:id', alias: '/articles/:id', name: 'article', component: empty },
      { path: '/login', name: 'login', component: empty },
    ],
  })
  router.beforeEach(to => {
    if (to.name !== 'login') return
    window.location.assign(to.fullPath)
    return false
  })
  // Resolve the current identity before the editor can briefly render and focus a guest sign-in link.
  await Promise.all([
    router.push(location.pathname + location.hash),
    refreshSession(options.signal, false).catch(() => undefined),
  ])
  options.signal.throwIfAborted()
  const app = createApp({
    render: () => h(FsusConfigProvider, { locale: siteLocale.value === 'zh-CN' ? zhCN : en }, {
      default: () => h(ArticleComments, {
        ref: controls,
        articleId: options.id,
        publication: options.publication,
        island: true,
        islandWriteEnabled: writeEnabled.value,
        onChanged: (notice, id) => options.onChange(t(notice), id),
      }),
    }),
  })
  app.use(router).mount(host)

  let focusObserver: MutationObserver | undefined
  return {
    open(intent, focus) {
      focusObserver?.disconnect()
      controls.value?.open(intent)
      if (!focus || !['write', 'reply', 'anonymous'].includes(intent.kind)) return
      host.focus({ preventScroll: true })
      const focusControl = () => {
        const field = host.querySelector<HTMLElement>('textarea:not(:disabled), .public-comment-sign-in-link')
        if (!field || document.activeElement !== host) return
        field.focus()
        focusObserver?.disconnect()
      }
      focusObserver = new MutationObserver(focusControl)
      focusObserver.observe(host, { childList: true, subtree: true, attributes: true, attributeFilter: ['disabled'] })
      void nextTick(focusControl)
    },
    clearReply() { controls.value?.clearReply() },
    setWriteEnabled(value) { writeEnabled.value = value },
    dispose() {
      focusObserver?.disconnect()
      app.unmount()
    },
  }
}
