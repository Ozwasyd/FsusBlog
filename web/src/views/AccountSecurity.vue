<script setup lang="ts">
import { t } from '../siteLocale'
import { RouterLink } from 'vue-router'
import { FsusEmptyState, FsusPageHeader } from '@ozwasyd/fsusui'
import { currentSession } from '../session'
import SiteDisplayName from './SiteDisplayName.vue'
import SiteMfaSection from './SiteMfaSection.vue'
import SitePasskeys from './SitePasskeys.vue'
import SitePqDeviceKeys from './SitePqDeviceKeys.vue'
import SiteRecoveryKey from './SiteRecoveryKey.vue'
import SiteSessions from './SiteSessions.vue'
</script>

<template>
  <main class="account-security">
    <FsusPageHeader class="account-page-header" :title="t('nav.security')" :subtitle="t('account.securitySummary')" />

    <div v-if="!currentSession" class="security-empty-surface">
      <FsusEmptyState variant="compact" :title="t('account.message113')">
        <p class="security-signed-out">
          <RouterLink class="security-login-link" to="/login">{{ t('page.login') }}</RouterLink>{{ ' ' }}{{ t('account.message3') }}
        </p>
      </FsusEmptyState>
    </div>

    <div v-else class="account-security-sections">
      <SiteDisplayName />
      <SiteMfaSection />
      <SitePasskeys />
      <SitePqDeviceKeys />
      <SiteRecoveryKey />
      <SiteSessions />
    </div>
  </main>
</template>

<style scoped lang="scss">
.account-security { display: grid; align-content: start; gap: var(--fsus-space-5); min-inline-size: 0; }
.account-page-header { margin-block-end: 0; }
.account-security-sections { display: grid; gap: var(--fsus-space-4); min-inline-size: 0; }
.security-empty-surface { max-inline-size: 38rem; border: 1px solid var(--fsus-color-border-lighter); border-radius: var(--fsus-radius-panel, 12px); background: var(--fsus-color-surface-base); padding: var(--fsus-space-5); }
.security-signed-out { margin: 0; font-size: var(--fsus-typography-caption-md-size); line-height: 1.6; color: var(--fsus-color-text-muted); }
.security-login-link { color: var(--fsus-scholarly-blue); font-weight: 500; text-decoration: none; }
.security-login-link:hover { text-decoration: underline; text-underline-offset: 4px; }
</style>
