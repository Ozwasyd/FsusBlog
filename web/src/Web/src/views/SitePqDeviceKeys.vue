<script setup lang="ts">
import { computed, onMounted, onUnmounted, ref, shallowRef, watch } from 'vue'
import {
  FsusAlert, FsusButton, FsusCopyableDetail, FsusInlineActions, FsusInput,
  FsusMetadataItem, FsusMetadataRow, FsusResourceList, FsusResourceListItem, FsusTag,
} from '@ozwasyd/fsusui'
import { ApiError } from '../../../Contracts/client'
import {
  clearLocalDevicePqKey, devicePqKeyApi, getLocalDevicePqIdentity,
  type BoundDevicePqKey, type LocalDevicePqIdentity,
} from '../../../Contracts/pq-device-key'
import SecuritySectionCard from '../components/SecuritySectionCard.vue'
import { getMediumShortDateTimeFormatter } from '../dateFormatCache'
import { currentSession, identityEpoch } from '../session'
import { siteLocale } from '../siteLocale'

const devices = shallowRef<readonly BoundDevicePqKey[]>([])
const localIdentity = shallowRef<LocalDevicePqIdentity | null>(null)
const enrollCode = ref('')
const enrollExpiresAt = ref('')
const enrollLabel = ref('')
const busy = ref(false)
const notice = ref('')
const failed = ref('')
const isZh = computed(() => siteLocale.value.startsWith('zh'))
const dateTime = computed(() => getMediumShortDateTimeFormatter(siteLocale.value))
const sessionId = computed(() => currentSession.value?.siteSessionId)
let activeCtrl: AbortController | undefined

function formatTime(iso: string): string {
  const ms = Date.parse(iso)
  return Number.isFinite(ms) ? dateTime.value.format(new Date(ms)) : iso
}

async function loadDevices() {
  if (!sessionId.value) {
    devices.value = []
    return
  }
  activeCtrl?.abort()
  const ctrl = activeCtrl = new AbortController()
  busy.value = true
  failed.value = ''
  try {
    const [res, local] = await Promise.all([
      devicePqKeyApi.list(ctrl.signal),
      getLocalDevicePqIdentity(),
    ])
    if (ctrl.signal.aborted) return
    devices.value = res.devices
    localIdentity.value = local
  } catch (err) {
    if (ctrl.signal.aborted) return
    if (err instanceof ApiError && err.status === 401) {
      devices.value = []
      return
    }
    failed.value = isZh.value ? '无法加载抗量子设备密钥列表。' : 'Unable to load post-quantum device keys.'
  } finally {
    if (activeCtrl === ctrl) {
      activeCtrl = undefined
      busy.value = false
    }
  }
}

async function createEnrollCode() {
  if (busy.value) return
  busy.value = true
  failed.value = ''
  notice.value = ''
  try {
    const res = await devicePqKeyApi.beginEnroll(enrollLabel.value.trim() || undefined)
    enrollCode.value = res.enrollCode
    enrollExpiresAt.value = res.expiresAtUtc
    enrollLabel.value = ''
    notice.value = isZh.value
      ? '已生成一次性新设备授权码（10 分钟内有效）。'
      : 'Issued one-time device enrollment code (valid for 10 minutes).'
  } catch {
    failed.value = isZh.value ? '生成设备授权码失败。' : 'Failed to issue device enrollment code.'
  } finally {
    busy.value = false
  }
}

async function revokeDevice(item: BoundDevicePqKey) {
  if (busy.value || item.revoked) return
  busy.value = true
  failed.value = ''
  notice.value = ''
  try {
    await devicePqKeyApi.revoke(item.deviceId)
    if (localIdentity.value?.deviceId === item.deviceId) {
      await clearLocalDevicePqKey()
      localIdentity.value = null
    }
    notice.value = isZh.value
      ? `已吊销设备 ${item.label} 并终止其关联会话。`
      : `Revoked device ${item.label} and terminated its bound sessions.`
    await loadDevices()
  } catch {
    failed.value = isZh.value ? '吊销抗量子设备密钥失败。' : 'Failed to revoke post-quantum device key.'
  } finally {
    busy.value = false
  }
}

onMounted(() => { void loadDevices() })
onUnmounted(() => { activeCtrl?.abort() })
watch([identityEpoch, sessionId], () => {
  enrollCode.value = ''
  notice.value = ''
  failed.value = ''
  void loadDevices()
})
</script>

<template>
  <SecuritySectionCard
    v-if="sessionId && (devices.length || failed || localIdentity)"
    heading-id="site-pq-devices-heading"
    :title="isZh ? '抗量子设备密钥（ML-DSA-65）' : 'Post-Quantum Device Keys (ML-DSA-65)'"
    :description="isZh
      ? '每个已绑定浏览器在本地以不可导出 AES-256-GCM 封装 ML-DSA-65 种子，在 Passkey 登录与提权时执行混合抗量子协同签名。'
      : 'Each bound browser wraps its ML-DSA-65 seed under a non-extractable AES-256-GCM key for hybrid post-quantum Passkey authentication and step-up.'"
    :flush="!failed"
    :has-body="true"
    landmark
  >
    <template #actions>
      <FsusButton native-type="button" :loading="busy" @click="createEnrollCode">
        {{ isZh ? '授权新设备' : 'Authorize New Device' }}
      </FsusButton>
    </template>

    <div v-if="notice" :class="{ 'pq-flush-banner': !failed }">
      <p class="pq-notice" role="status">{{ notice }}</p>
    </div>

    <FsusAlert v-if="failed" :title="failed" tone="danger" :closable="false" show-icon />

    <div v-if="enrollCode" class="pq-enroll-panel">
      <FsusCopyableDetail
        :label="isZh ? '新设备授权码（10 分钟有效）' : 'Device Enrollment Code (valid 10m)'"
        :value="enrollCode"
      />
      <p v-if="enrollExpiresAt" class="pq-hint">
        {{ isZh ? '过期时间：' : 'Expires: ' }}{{ formatTime(enrollExpiresAt) }}
      </p>
    </div>

    <div v-if="!enrollCode" class="pq-label-bar">
      <FsusInput
        id="pq-device-enroll-label"
        :model-value="enrollLabel"
        :placeholder="isZh ? '新设备备注（可选）' : 'New device label (optional)'"
        :maxlength="128"
        @update:model-value="v => enrollLabel = String(v)"
      />
    </div>

    <FsusResourceList v-if="devices.length">
      <FsusResourceListItem
        v-for="item in devices"
        :key="item.deviceId"
        :title="item.label || item.deviceId"
      >
        <div class="pq-tags">
          <FsusTag size="sm" tone="info">{{ item.algorithm }}</FsusTag>
          <FsusTag v-if="item.current" size="sm" tone="success">{{ isZh ? '当前设备' : 'Current' }}</FsusTag>
          <FsusTag v-if="item.revoked" size="sm" tone="danger">{{ isZh ? '已吊销' : 'Revoked' }}</FsusTag>
        </div>

        <template v-if="!item.revoked" #actions>
          <FsusInlineActions>
            <FsusButton
              native-type="button"
              variant="ghost"
              tone="danger"
              :disabled="busy"
              @click="revokeDevice(item)"
            >
              {{ isZh ? '吊销' : 'Revoke' }}
            </FsusButton>
          </FsusInlineActions>
        </template>

        <FsusMetadataRow>
          <FsusMetadataItem :label="isZh ? '公钥 SHA-384' : 'Public Key SHA-384'">
            <code>{{ item.publicKeyDigestHex.slice(0, 24) }}…</code>
          </FsusMetadataItem>
          <FsusMetadataItem :label="isZh ? '绑定时间' : 'Bound'" :value="formatTime(item.createdAtUtc)" />
          <FsusMetadataItem
            v-if="item.lastUsedAtUtc"
            :label="isZh ? '最近使用' : 'Last used'"
            :value="formatTime(item.lastUsedAtUtc)"
          />
        </FsusMetadataRow>
      </FsusResourceListItem>
    </FsusResourceList>
  </SecuritySectionCard>
</template>

<style scoped>
.pq-flush-banner { padding: var(--fsus-space-3) var(--fsus-space-4) 0; }
.pq-notice { margin: 0; font-size: var(--fsus-typography-caption-md-size); color: var(--fsus-color-text-muted); }
.pq-enroll-panel { display: grid; gap: var(--fsus-space-2); padding: var(--fsus-space-3) var(--fsus-space-4); }
.pq-label-bar { padding: var(--fsus-space-3) var(--fsus-space-4) var(--fsus-space-2); max-inline-size: 24rem; }
.pq-hint { margin: 0; font-size: var(--fsus-typography-caption-md-size); color: var(--fsus-color-text-muted); }
.pq-tags { display: flex; flex-wrap: wrap; gap: var(--fsus-space-2); margin-block-end: var(--fsus-space-2); }
</style>
