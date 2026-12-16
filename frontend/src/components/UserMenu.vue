<script setup>
import { computed, onMounted, onUnmounted, ref } from "vue";
import { request } from "../api/http.js";

const open = ref(false);
const loading = ref(false);
const uploading = ref(false);
const error = ref("");
const profile = ref(null);
const fileInput = ref(null);
const rootEl = ref(null);
const sharePlay = ref(false);
const shareBusy = ref(false);
const shareMsg = ref("");
const playTitleCount = ref(0);

const displayName = computed(() => profile.value?.name || "未命名用户");
const expiresLabel = computed(() => formatExpires(profile.value?.expires_at));
const statusLabel = computed(() => profile.value?.status_label || profile.value?.status || "—");
const avatarUrl = computed(() => profile.value?.avatar_url || "");

function formatExpires(value) {
  if (!value) return "—";
  const text = String(value).replace("T", " ").replace(/\.\d+Z$/, "").replace("Z", "");
  return text.slice(0, 16);
}

function toggle() {
  open.value = !open.value;
  if (open.value) loadProfile();
}

function close() {
  open.value = false;
}

async function loadProfile() {
  loading.value = true;
  error.value = "";
  try {
    const data = await request("/api/client/profile");
    profile.value = data.profile || null;
  } catch {
    error.value = "无法读取用户信息";
  } finally {
    loading.value = false;
  }
  try {
    const play = await request("/api/client/play-activity");
    sharePlay.value = !!play.share;
    playTitleCount.value = Number(play.local_titles?.length || play.total || 0);
  } catch {
    /* 游玩记录接口失败不阻断资料 */
  }
}

async function toggleSharePlay() {
  if (shareBusy.value) return;
  shareBusy.value = true;
  shareMsg.value = "";
  const next = !sharePlay.value;
  try {
    const data = await request("/api/client/play-activity", {
      method: "PUT",
      body: JSON.stringify({ share: next, scan: true }),
    });
    sharePlay.value = !!data.share;
    playTitleCount.value = Number(data.local_titles?.length || data.title_count || 0);
    shareMsg.value = next
      ? `已开启公开 · 本机扫描到 ${playTitleCount.value} 个 Title`
      : "已关闭公开游玩记录";
  } catch {
    shareMsg.value = "更新失败，请稍后重试";
  } finally {
    shareBusy.value = false;
  }
}

function pickAvatar() {
  fileInput.value?.click();
}

function readFileAsDataUrl(file) {
  return new Promise((resolve, reject) => {
    const reader = new FileReader();
    reader.onload = () => resolve(String(reader.result || ""));
    reader.onerror = () => reject(new Error("read_failed"));
    reader.readAsDataURL(file);
  });
}

function resizeImage(dataUrl, maxSize = 256) {
  return new Promise((resolve, reject) => {
    const img = new Image();
    img.onload = () => {
      const scale = Math.min(1, maxSize / Math.max(img.width, img.height));
      const w = Math.max(1, Math.round(img.width * scale));
      const h = Math.max(1, Math.round(img.height * scale));
      const canvas = document.createElement("canvas");
      canvas.width = w;
      canvas.height = h;
      const ctx = canvas.getContext("2d");
      if (!ctx) {
        reject(new Error("canvas_unavailable"));
        return;
      }
      ctx.drawImage(img, 0, 0, w, h);
      resolve(canvas.toDataURL("image/jpeg", 0.88));
    };
    img.onerror = () => reject(new Error("image_invalid"));
    img.src = dataUrl;
  });
}

async function onAvatarSelected(event) {
  const file = event.target?.files?.[0];
  event.target.value = "";
  if (!file) return;
  if (!/^image\/(jpeg|jpg|png|webp)$/i.test(file.type)) {
    error.value = "请选择 JPG / PNG / WebP 图片";
    return;
  }
  uploading.value = true;
  error.value = "";
  try {
    const raw = await readFileAsDataUrl(file);
    const avatar = await resizeImage(raw, 256);
    const data = await request("/api/client/profile", {
      method: "PUT",
      body: JSON.stringify({ avatar }),
    });
    profile.value = data.profile || profile.value;
  } catch (err) {
    const code = err?.payload?.error;
    if (code === "avatar_too_large") error.value = "头像太大，请换一张小一点的图";
    else if (code === "avatar_invalid") error.value = "头像格式不支持";
    else error.value = "头像更新失败";
  } finally {
    uploading.value = false;
  }
}

async function clearAvatar() {
  uploading.value = true;
  error.value = "";
  try {
    const data = await request("/api/client/profile", {
      method: "PUT",
      body: JSON.stringify({ avatar: "" }),
    });
    profile.value = data.profile || profile.value;
  } catch {
    error.value = "清除头像失败";
  } finally {
    uploading.value = false;
  }
}

const logoutBusy = ref(false);

async function logout() {
  if (logoutBusy.value) return;
  logoutBusy.value = true;
  error.value = "";
  try {
    await request("/api/client/session", { method: "DELETE" });
    close();
    window.location.reload();
  } catch {
    error.value = "退出失败，请稍后重试";
    logoutBusy.value = false;
  }
}

function onDocPointer(event) {
  const target = event.target;
  if (!(target instanceof Element)) return;
  if (rootEl.value?.contains(target)) return;
  close();
}

onMounted(() => {
  loadProfile();
  document.addEventListener("pointerdown", onDocPointer);
});

onUnmounted(() => {
  document.removeEventListener("pointerdown", onDocPointer);
});

defineExpose({ refresh: loadProfile });
</script>

<template>
  <div ref="rootEl" class="user-menu" :class="{ open }">
    <button
      type="button"
      class="user-trigger topbar-action"
      :title="displayName"
      aria-label="用户信息"
      :aria-expanded="open"
      @click.stop="toggle"
    >
      <img v-if="avatarUrl" class="user-avatar" :src="avatarUrl" alt="" />
      <svg v-else class="topbar-icon" viewBox="0 0 24 24" aria-hidden="true">
        <circle cx="12" cy="8.5" r="3.4" fill="none" stroke="currentColor" stroke-width="1.8" />
        <path
          d="M5.5 19c1.4-3.2 3.7-4.8 6.5-4.8S17.1 15.8 18.5 19"
          fill="none"
          stroke="currentColor"
          stroke-width="1.8"
          stroke-linecap="round"
        />
      </svg>
    </button>

    <div v-if="open" class="user-panel" role="dialog" aria-label="用户资料">
      <div class="user-panel-head">
        <button type="button" class="avatar-edit" :disabled="uploading" @click="pickAvatar">
          <img v-if="avatarUrl" :src="avatarUrl" alt="" />
          <span v-else class="avatar-fallback">{{ displayName.slice(0, 2) }}</span>
          <span class="avatar-hint">{{ uploading ? "上传中…" : "改头像" }}</span>
        </button>
        <div class="user-meta">
          <strong>{{ displayName }}</strong>
          <span>状态 · {{ statusLabel }}</span>
          <span>有效期至 · {{ expiresLabel }}</span>
          <span v-if="profile?.token_hint">Token · {{ profile.token_hint }}</span>
        </div>
      </div>
      <p v-if="loading" class="user-msg">加载中…</p>
      <p v-else-if="error" class="user-error">{{ error }}</p>
      <div class="share-row">
        <div class="share-copy">
          <strong>公开游玩记录</strong>
          <span>根据本机存档（SaveMgr 路径）向群组展示脱敏「谁在玩」</span>
        </div>
        <button
          type="button"
          class="share-toggle"
          :class="{ on: sharePlay }"
          :disabled="shareBusy"
          :aria-pressed="sharePlay"
          @click="toggleSharePlay"
        >
          {{ shareBusy ? "…" : sharePlay ? "开" : "关" }}
        </button>
      </div>
      <p v-if="shareMsg" class="user-msg">{{ shareMsg }}</p>
      <div class="user-actions">
        <button type="button" class="ghost" :disabled="uploading" @click="pickAvatar">更换头像</button>
        <button
          type="button"
          class="ghost"
          :disabled="uploading || !avatarUrl"
          @click="clearAvatar"
        >
          恢复默认
        </button>
        <button type="button" class="ghost danger" :disabled="logoutBusy" @click="logout">
          {{ logoutBusy ? "退出中…" : "退出登录" }}
        </button>
      </div>
      <input
        ref="fileInput"
        class="file-hidden"
        type="file"
        accept="image/jpeg,image/png,image/webp"
        @change="onAvatarSelected"
      />
    </div>
  </div>
</template>

<style scoped>
.user-menu {
  position: relative;
}

.user-trigger {
  background: rgba(255, 255, 255, 0.12);
  border-color: rgba(255, 255, 255, 0.18);
  color: rgba(255, 255, 255, 0.88);
}

.user-trigger:hover,
.user-menu.open .user-trigger {
  background: rgba(255, 255, 255, 0.18);
  border-color: rgba(30, 144, 255, 0.55);
  color: #fff;
}

.user-avatar {
  width: 28px;
  height: 28px;
  border-radius: 50%;
  object-fit: cover;
  display: block;
}

.user-panel {
  position: absolute;
  top: calc(100% + 10px);
  right: 0;
  z-index: 50;
  width: min(320px, calc(100vw - 24px));
  padding: 14px;
  border-radius: 14px;
  border: 1px solid rgba(255, 255, 255, 0.12);
  background: rgba(12, 18, 30, 0.96);
  box-shadow: 0 18px 48px rgba(0, 0, 0, 0.45);
  display: grid;
  gap: 12px;
}

.user-panel-head {
  display: grid;
  grid-template-columns: 72px 1fr;
  gap: 12px;
  align-items: center;
}

.avatar-edit {
  position: relative;
  width: 72px;
  height: 72px;
  border: 0;
  padding: 0;
  border-radius: 50%;
  overflow: hidden;
  cursor: pointer;
  background: rgba(255, 255, 255, 0.06);
}

.avatar-edit img,
.avatar-fallback {
  width: 100%;
  height: 100%;
  display: grid;
  place-items: center;
  object-fit: cover;
  font-size: 0.95rem;
  font-weight: 700;
  color: #fff;
}

.avatar-hint {
  position: absolute;
  inset: auto 0 0;
  padding: 4px 0;
  background: rgba(0, 0, 0, 0.55);
  color: #fff;
  font-size: 0.68rem;
  text-align: center;
}

.share-row {
  display: grid;
  grid-template-columns: 1fr auto;
  gap: 10px;
  align-items: center;
  padding: 10px 12px;
  border-radius: 10px;
  background: rgba(255, 255, 255, 0.04);
}

.share-copy {
  display: grid;
  gap: 2px;
  min-width: 0;
}

.share-copy strong {
  font-size: 0.86rem;
}

.share-copy span {
  font-size: 0.72rem;
  color: rgba(255, 255, 255, 0.55);
  line-height: 1.35;
}

.share-toggle {
  min-width: 44px;
  height: 28px;
  border: 0;
  border-radius: 999px;
  padding: 0 10px;
  font-size: 0.78rem;
  font-weight: 700;
  cursor: pointer;
  color: #fff;
  background: rgba(255, 255, 255, 0.12);
}

.share-toggle.on {
  background: #2d6cdf;
}

.user-meta {
  display: grid;
  gap: 4px;
  min-width: 0;
}

.user-meta strong {
  font-size: 1rem;
  overflow: hidden;
  text-overflow: ellipsis;
  white-space: nowrap;
}

.user-meta span {
  color: rgba(255, 255, 255, 0.55);
  font-size: 0.78rem;
}

.user-actions {
  display: flex;
  flex-wrap: wrap;
  gap: 8px;
}

.user-actions .ghost {
  height: 34px;
  padding: 0 12px;
  border-radius: 8px;
  border: 1px solid rgba(255, 255, 255, 0.14);
  background: transparent;
  color: rgba(255, 255, 255, 0.82);
  cursor: pointer;
}

.user-actions .ghost:disabled {
  opacity: 0.45;
  cursor: default;
}

.user-actions .ghost.danger {
  border-color: rgba(255, 120, 120, 0.35);
  color: #ffb0b0;
}

.user-msg,
.user-error {
  margin: 0;
  font-size: 0.8rem;
}

.user-error {
  color: #ff8f8f;
}

.file-hidden {
  display: none;
}
</style>
