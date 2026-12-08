<script setup lang="ts">
import type { HTMLAttributes } from 'vue'
import { t, type MessageKey } from '../siteLocale'
import { computed, defineAsyncComponent, onMounted, onUnmounted, ref, shallowRef, watch } from 'vue'
import { useRoute, useRouter } from 'vue-router'
import type { ThemeMode } from '@ozwasyd/fsusui/theme'
import AccountWorkspace from '../AccountWorkspace.vue'
import SiteAuthLayout from '../SiteAuthLayout.vue'
import { adminWorkspaceNavGroups, adminWorkspacePages } from '../adminWorkspaceRoutes'
import { FsusAlert, FsusButton, FsusPageHeader, FsusSkeleton } from '@ozwasyd/fsusui'
const AdminAccountWorkspace = defineAsyncComponent(() => import('./AdminAccountWorkspace.vue'))
const AdminInteractionWorkspace = defineAsyncComponent(() => import('./AdminInteractionWorkspace.vue'))
const AdminArticlesWorkspace = defineAsyncComponent(() => import('./AdminArticlesWorkspace.vue'))
const AdminSiteWorkspace = defineAsyncComponent(() => import('./AdminSiteWorkspace.vue'))
const AdminAnalyticsWorkspace = defineAsyncComponent(() => import('./AdminAnalyticsWorkspace.vue'))
const AdminV3ShieldWorkspace = defineAsyncComponent(() => import('./AdminV3ShieldWorkspace.vue'))
const AdminV3OpsWorkspace = defineAsyncComponent(() => import('./AdminV3OpsWorkspace.vue'))
import { ApiError } from '../../contracts/aeds'
import { currentAuthorSession, credentialEpoch, refreshSession, signOut } from '../session'
import { readInitialAdminEntry } from '../workspacePreload'
import { readAdminAuthority, type AdminAuthority, type AdminSession } from '../../contracts/admin-identity'

defineProps<{ themeMode?: ThemeMode }>()
const emit = defineEmits<{ theme: [mode: ThemeMode] }>()
const route = useRoute()
const router = useRouter()
const section = computed(() => adminWorkspacePages.find(page => page.name === route.name) ?? adminWorkspacePages.at(-1)!)
const adminUsesHttps = globalThis.location?.protocol === 'https:'
const lifetime = new AbortController()
const authority = shallowRef<AdminAuthority | null>(null)
const canUsePasskeys = globalThis.isSecureContext && typeof PublicKeyCredential === 'function'
const busy = ref(false)
const failure = ref<MessageKey | ''>('')
const sessionAuthority = shallowRef(new AbortController())
const sessionEpoch = ref(0)
let expiryTimer: ReturnType<typeof setTimeout> | undefined
let revalidateRequest: AbortController | undefined

function sameAdminAuthority(a: AdminAuthority | null, b: AdminAuthority | null): boolean {
  if (a === b) return true
  if (!a || !b || a.status !== b.status) return false
  if (a.status !== 'active' || b.status !== 'active') return true
  return a.session.handle === b.session.handle &&
    a.session.generation === b.session.generation &&
    a.session.permissionSession === b.session.permissionSession &&
    a.session.appearanceEnabled === b.session.appearanceEnabled &&
    a.session.siteConfigEnabled === b.session.siteConfigEnabled
}

function scheduleExpiry(session: AdminSession) {
  clearTimeout(expiryTimer)
  const remaining = session.expiresAt - Date.now()
  if (remaining <= 0) {
    setAuthority({ status: 'signed-out' })
    void redirectToLogin()
    return
  }
  expiryTimer = setTimeout(() => {
    if (authority.value?.status === 'active' && authority.value.session === session) {
      void revalidateOnVisible()
    }
  }, Math.min(remaining, 2_147_483_647))
}

function resetSessionScope() {
  sessionAuthority.value.abort()
  sessionAuthority.value = new AbortController()
  sessionEpoch.value++
}

function setAuthority(next: AdminAuthority | null) {
  revalidateRequest?.abort()
  revalidateRequest = undefined
  clearTimeout(expiryTimer)
  resetSessionScope()
  if (next?.status === 'active') {
    if (next.session.expiresAt <= Date.now()) {
      authority.value = { status: 'signed-out' }
      return
    }
    authority.value = next
    scheduleExpiry(next.session)
    return
  }
  authority.value = next
}

async function redirectToLogin(): Promise<boolean> {
  if (lifetime.signal.aborted) return false
  await router.replace({ name: 'login', query: { redirect: route.fullPath } })
  return true
}

async function run(task: () => Promise<void>, onFailure: MessageKey) {
  if (busy.value || lifetime.signal.aborted) return
  busy.value = true
  failure.value = ''
  try { await task() }
  catch { if (!lifetime.signal.aborted) failure.value = onFailure }
  finally { if (!lifetime.signal.aborted) busy.value = false }
}

function refresh() {
  return run(async () => {
    setAuthority(null)
    await refreshSession(lifetime.signal).catch(() => {})
    if (lifetime.signal.aborted) return
    const next = await readAdminAuthority(lifetime.signal)
    if (lifetime.signal.aborted) return
    if (next.status === 'signed-out' && await redirectToLogin()) return
    setAuthority(next)
  }, 'admin.accessCheckFailed')
}

async function revalidateOnVisible() {
  if (busy.value || lifetime.signal.aborted || revalidateRequest) return
  if (authority.value?.status !== 'active') {
    void refresh()
    return
  }
  const check = new AbortController()
  revalidateRequest = check
  const signal = AbortSignal.any([lifetime.signal, check.signal])
  try {
    await refreshSession(signal).catch(() => {})
    if (signal.aborted || revalidateRequest !== check) return
    const next = await readAdminAuthority(signal)
    if (signal.aborted || revalidateRequest !== check) return
    if (next.status === 'signed-out') {
      setAuthority(next)
      await redirectToLogin()
      return
    }
    if (next.status === 'active' && sameAdminAuthority(authority.value, next)) {
      if (authority.value.session.expiresAt !== next.session.expiresAt) {
        authority.value = next
        scheduleExpiry(next.session)
      }
      return
    }
    setAuthority(next)
  } catch {
    if (signal.aborted || revalidateRequest !== check) return
    if (authority.value?.status === 'active' && authority.value.session.expiresAt <= Date.now()) {
      setAuthority({ status: 'signed-out' })
      void redirectToLogin()
    }
  } finally {
    if (revalidateRequest === check) revalidateRequest = undefined
  }
}

function whenVisible() {
  if (document.visibilityState === 'visible') void revalidateOnVisible()
}

const initialAdmin = readInitialAdminEntry()
if (initialAdmin) {
  setAuthority(initialAdmin.authority)
}

watch(credentialEpoch, () => {
  if (busy.value || lifetime.signal.aborted) return
  if (authority.value?.status !== 'active') return
  const unified = currentAuthorSession.value
  if (!unified) {
    setAuthority({ status: 'signed-out' })
    void redirectToLogin()
    return
  }
  if (unified.permissionSession && unified.permissionSession !== authority.value.session.permissionSession) {
    void revalidateOnVisible()
  }
})

onMounted(() => {
  if (!initialAdmin) void refresh()
  else if (authority.value?.status === 'signed-out') void redirectToLogin()
  document.addEventListener('visibilitychange', whenVisible)
})
onUnmounted(() => {
  revalidateRequest?.abort()
  revalidateRequest = undefined
  lifetime.abort()
  clearTimeout(expiryTimer)
  resetSessionScope()
  document.removeEventListener('visibilitychange', whenVisible)
})

const navGroups = computed(() =>
  adminWorkspaceNavGroups.map(group => ({
    key: group.key,
    label: t(group.label),
    links: group.links.map(({ path, label }) => ({ to: path, label: t(label) })),
  })),
)

function handleSessionLoss(error: unknown): boolean {
  if (!(error instanceof ApiError) || error.status !== 401) return false
  setAuthority({ status: 'signed-out' })
  failure.value = 'admin.sessionLost'
  void redirectToLogin()
  return true
}

function updateSessionHandle(handle: string) {
  if (authority.value?.status !== 'active') return
  authority.value = { status: 'active', session: { ...authority.value.session, handle } }
}

function logOut() {
  if (authority.value?.status !== 'active') return
  return run(async () => {
    setAuthority(null)
    await signOut(lifetime.signal)
    if (lifetime.signal.aborted) return
    await router.replace({ name: 'home' })
  }, 'admin.logoutUnconfirmed')
}
</script>

<template>
  <AccountWorkspace v-if="authority?.status === 'active'" home="/" :label="t('admin.menu')" :groups="navGroups"
    surface="task" :theme-mode="themeMode" @theme="emit('theme', $event)">
    <template #actions="{ drawer }">
      <FsusButton :variant="drawer ? 'default' : 'ghost'" :loading="busy" @click="logOut">{{ t('admin.logout') }}</FsusButton>
    </template>
    <main class="admin-workspace">
      <FsusPageHeader :title="t(section.label)" :subtitle="section.section === 'identity' ? t('admin.accountSummary') : undefined" v-bind="({ 'data-fsus-density': 'compact' }) as HTMLAttributes" />
      <FsusAlert v-if="failure" :title="t(failure)" tone="danger" :closable="false" show-icon />
      <div class="admin-sections">
        <AdminAccountWorkspace v-if="section.section === 'identity'" :key="sessionEpoch"
          :session="authority.session" :session-signal="sessionAuthority.signal"
          :can-use-passkeys="canUsePasskeys" :busy="busy"
          @session-lost="handleSessionLoss" @handle-updated="updateSessionHandle" @revalidate="revalidateOnVisible" />
        <AdminInteractionWorkspace v-if="section.section === 'interaction'" :key="sessionEpoch" :session="authority.session"
          :session-signal="sessionAuthority.signal" :show-risk-controls="adminUsesHttps" @session-lost="handleSessionLoss" />
        <AdminV3ShieldWorkspace v-if="section.section === 'shield'" :key="sessionEpoch"
          :session-signal="sessionAuthority.signal" @session-lost="handleSessionLoss" />
        <AdminV3OpsWorkspace v-if="section.section === 'ops'" :key="sessionEpoch"
          :session-signal="sessionAuthority.signal" @session-lost="handleSessionLoss" />
        <AdminArticlesWorkspace v-if="section.section === 'articles'" :key="sessionEpoch"
          :session-signal="sessionAuthority.signal" :can-rollback="canUsePasskeys" @session-lost="handleSessionLoss" />
        <AdminSiteWorkspace v-if="section.section === 'site'" :key="sessionEpoch"
          :session="authority.session" :session-signal="sessionAuthority.signal"
          @session-lost="handleSessionLoss" @authority-changed="setAuthority" />
        <AdminAnalyticsWorkspace v-if="section.section === 'analytics'" :key="sessionEpoch"
          :session="authority.session" :session-signal="sessionAuthority.signal" @session-lost="handleSessionLoss" />
      </div>
    </main>
  </AccountWorkspace>
  <SiteAuthLayout v-else :theme-mode="themeMode" @theme="emit('theme', $event)">
    <div class="admin-login-surface">
      <FsusPageHeader :title="t('admin.access')" />
      <FsusAlert v-if="failure" :title="t(failure)" tone="danger" :closable="false" show-icon />
      <FsusAlert v-if="authority?.status === 'unavailable'" :title="t('admin.accessUnavailable')" tone="info" :closable="false" show-icon />
      <div v-else-if="authority?.status === 'signed-out'" class="admin-login-actions">
        <FsusButton variant="primary" @click="redirectToLogin">{{ t('nav.login') }}</FsusButton>
      </div>
      <div v-else-if="authority === null && busy" class="admin-status-skeleton">
        <FsusSkeleton :rows="2" animated />
        <p class="admin-status-text" role="status">{{ t('admin.checkingAccess') }}</p>
      </div>
      <FsusButton v-else-if="authority === null" @click="refresh">{{ t('admin.reloadAccess') }}</FsusButton>
    </div>
  </SiteAuthLayout>
</template>

<style scoped lang="scss">
.admin-workspace { display: grid; gap: var(--fsus-space-4); min-inline-size: 0; }
.admin-sections { display: grid; gap: var(--fsus-space-5); min-inline-size: 0; }
.admin-status-skeleton { display: grid; gap: var(--fsus-space-3); justify-items: stretch; }
.admin-status-text { margin: 0; color: var(--fsus-color-text-quiet); font-size: var(--fsus-typography-body-md-size); }
.admin-login-surface { display: grid; gap: var(--fsus-space-5); }
.admin-login-actions { display: flex; flex-wrap: wrap; gap: var(--fsus-space-2); align-items: center; }
</style>
