<script setup>
import { nextTick, onBeforeUnmount, ref, watch } from "vue";
import {
  DEFAULT_SERVER_PORT,
  buildOrigin,
  fetchClientSettings,
  parseOrigin,
  probeUpstream,
  saveApiOrigin,
  saveClientSettings,
} from "../api/serverConfig.js";

const props = defineProps({
  open: { type: Boolean, default: false },
});

const emit = defineEmits(["close", "updated"]);

const loading = ref(false);
const saving = ref(false);
const error = ref("");
const serverHost = ref("");
const serverPort = ref(DEFAULT_SERVER_PORT);
const licenseToken = ref("");
const hostInput = ref(null);
let abortCtrl = null;

function mapError(err) {
  const code = err?.payload?.error;
  if (code === "request_timeout") return "连接超时，地址可能已写入；请确认 IP/端口后重试";
  if (code === "license_bound_elsewhere") {
    const label = err?.payload?.bound_device?.device_label || "其他主机";
    return `该 Token 已在「${label}」登录，请管理员解绑后再试`;
  }
  if (code === "license_missing") return "Token 须为 8 位字母或数字";
  if (code === "license_not_found" || code === "license_invalid") return "Token 无效";
  if (code === "api_origin_invalid") return "服务器 IP 或端口不正确";
  if (code === "api_unavailable") return "地址已保存，但连不上该服务器";
  return "保存失败，请稍后重试";
}

function cancelPending() {
  if (abortCtrl) {
    abortCtrl.abort();
    abortCtrl = null;
  }
}

async function loadCurrent() {
  cancelPending();
  loading.value = true;
  error.value = "";
  abortCtrl = typeof AbortController !== "undefined" ? new AbortController() : null;
  try {
    const data = await fetchClientSettings({
      timeoutMs: 6000,
      signal: abortCtrl?.signal,
    });
    const parsed = parseOrigin(data.api_origin || "");
    serverHost.value = parsed.host || "";
    serverPort.value = parsed.port || DEFAULT_SERVER_PORT;
    licenseToken.value = String(data.token || "");
  } catch {
    /* 读失败也让用户手填，不卡死弹窗 */
  } finally {
    abortCtrl = null;
    loading.value = false;
    await nextTick();
    hostInput.value?.focus?.();
  }
}

watch(
  () => props.open,
  (visible) => {
    if (!visible) {
      cancelPending();
      saving.value = false;
      loading.value = false;
      return;
    }
    loadCurrent();
  },
);

onBeforeUnmount(() => cancelPending());

function dismiss() {
  cancelPending();
  saving.value = false;
  emit("close");
}

async function submit() {
  if (saving.value) return;
  error.value = "";
  const host = String(serverHost.value || "").trim();
  if (!host) {
    error.value = "请填写服务器 IP";
    return;
  }
  let port = Number(serverPort.value);
  if (!Number.isFinite(port) || port <= 0 || port > 65535) {
    error.value = "端口无效，请填写 1–65535";
    return;
  }
  const token = String(licenseToken.value || "").trim().toUpperCase();
  if (token && !/^[A-Z0-9]{8}$/.test(token)) {
    error.value = "Token 须为 8 位字母或数字";
    return;
  }

  cancelPending();
  abortCtrl = typeof AbortController !== "undefined" ? new AbortController() : null;
  const signal = abortCtrl?.signal;
  saving.value = true;
  const origin = buildOrigin(host, port);

  try {
    // 1) 先只写地址，保证最快落盘，避免绑定卡住时什么都没存
    await saveApiOrigin(origin, { timeoutMs: 5000, signal });

    // 2) 有 Token 再绑定；失败也保留已写地址
    if (token) {
      try {
        await saveClientSettings(
          { apiOrigin: origin, token },
          { timeoutMs: 10000, signal },
        );
      } catch (bindErr) {
        error.value = mapError(bindErr);
        return;
      }
    }

    // 3) 短探测；不通也不整页刷新
    const probe = await probeUpstream({ timeoutMs: 4000, signal });
    if (!probe.ok) {
      error.value = `地址已保存，但仍访问不到 ${origin}/api/health，请确认该服务已启动`;
      emit("updated", { api_origin: origin, soft: true });
      return;
    }

    licenseToken.value = token;
    emit("updated", { api_origin: origin, soft: true });
    emit("close");
  } catch (err) {
    error.value = mapError(err);
  } finally {
    abortCtrl = null;
    saving.value = false;
  }
}
</script>

<template>
  <div
    v-if="open"
    class="srv-dialog"
    role="dialog"
    aria-modal="true"
    aria-labelledby="settings-title"
    @click.self="dismiss"
  >
    <div class="srv-card">
      <h2 id="settings-title">连接设置</h2>
      <p class="srv-msg">服务器地址和 Token 从本机 config 读出，保存后写回同一份 config。</p>
      <form class="srv-form" @submit.prevent="submit">
        <div class="srv-host-row">
          <label class="srv-field">
            服务器 IP
            <input
              ref="hostInput"
              v-model="serverHost"
              type="text"
              autocomplete="off"
              inputmode="decimal"
              placeholder="例如 192.168.1.10"
              :disabled="loading || saving"
            />
          </label>
          <label class="srv-field srv-port">
            端口
            <input
              v-model.number="serverPort"
              type="number"
              min="1"
              max="65535"
              step="1"
              autocomplete="off"
              placeholder="端口"
              :disabled="loading || saving"
            />
          </label>
        </div>
        <label class="srv-field">
          Token
          <input
            v-model="licenseToken"
            type="text"
            autocomplete="off"
            maxlength="8"
            placeholder="8 位字母或数字"
            :disabled="loading || saving"
          />
        </label>
        <p class="srv-hint">填写服务端实际 IP/端口；保存后探测该地址。留空 Token 只改地址。</p>
        <p v-if="error" class="srv-error">{{ error }}</p>
        <div class="srv-actions">
          <button type="button" class="srv-btn ghost" @click="dismiss">
            {{ saving ? "取消等待" : "取消" }}
          </button>
          <button type="submit" class="srv-btn" :disabled="loading || saving">
            {{ saving ? "保存中…" : "保存" }}
          </button>
        </div>
      </form>
    </div>
  </div>
</template>

<style scoped>
.srv-dialog {
  position: fixed;
  inset: 0;
  z-index: 200;
  display: grid;
  place-items: center;
  padding: 24px;
  background: rgba(3, 6, 12, 0.72);
}

.srv-card {
  width: min(440px, 100%);
  border-radius: 18px;
  padding: 22px 20px 18px;
  background: rgba(14, 20, 32, 0.96);
  border: 1px solid rgba(255, 255, 255, 0.12);
  box-shadow: 0 24px 64px rgba(0, 0, 0, 0.5);
}

.srv-card h2 {
  margin: 0 0 8px;
  font-size: 1.15rem;
  font-weight: 700;
}

.srv-msg,
.srv-hint {
  margin: 0 0 14px;
  color: rgba(255, 255, 255, 0.62);
  font-size: 0.88rem;
  line-height: 1.5;
}

.srv-form {
  display: grid;
  gap: 12px;
}

.srv-host-row {
  display: grid;
  grid-template-columns: minmax(0, 1fr) 108px;
  gap: 10px;
}

.srv-field {
  display: grid;
  gap: 6px;
  font-size: 0.84rem;
  color: rgba(255, 255, 255, 0.72);
}

.srv-field input {
  height: 42px;
  border-radius: 10px;
  border: 1px solid rgba(255, 255, 255, 0.14);
  background: rgba(0, 0, 0, 0.35);
  color: #fff;
  padding: 0 12px;
  font: inherit;
}

.srv-field input:focus {
  outline: none;
  border-color: rgba(30, 144, 255, 0.85);
  box-shadow: 0 0 0 2px rgba(30, 144, 255, 0.25);
}

.srv-port input {
  text-align: center;
}

.srv-error {
  margin: 0;
  color: #ff8f8f;
  font-size: 0.84rem;
}

.srv-actions {
  display: grid;
  grid-template-columns: 1fr 1.2fr;
  gap: 10px;
}

.srv-btn {
  height: 42px;
  border: 0;
  border-radius: 10px;
  background: #1e90ff;
  color: #fff;
  font-weight: 650;
  cursor: pointer;
}

.srv-btn.ghost {
  background: transparent;
  border: 1px solid rgba(255, 255, 255, 0.18);
  color: rgba(255, 255, 255, 0.88);
}

.srv-btn:disabled {
  opacity: 0.65;
  cursor: default;
}
</style>
