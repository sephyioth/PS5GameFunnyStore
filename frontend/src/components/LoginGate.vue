<script setup>
import { onMounted, ref } from "vue";
import { request } from "../api/http.js";
import {
  DEFAULT_SERVER_PORT,
  buildOrigin as buildOriginFromParts,
  rememberServer,
  resolveServerFormDefaults,
} from "../api/serverConfig.js";

const emit = defineEmits(["ready"]);

const loading = ref(true);
const submitting = ref(false);
const confirming = ref(false);
const error = ref("");
const serverHost = ref("");
const serverPort = ref(DEFAULT_SERVER_PORT);
const licenseToken = ref("");
const deviceLabel = ref("");
const step = ref("form"); // form | confirm
const preview = ref(null);

function buildOrigin() {
  return buildOriginFromParts(serverHost.value, serverPort.value);
}

function mapLoginError(err) {
  const code = err?.payload?.error;
  if (code === "license_bound_elsewhere") {
    const label = err?.payload?.bound_device?.device_label || "其他主机";
    return `该 Token 已在「${label}」登录，请管理员解绑后再试`;
  }
  if (code === "license_revoked" || code === "license_expired" || code === "license_invalid") {
    return "Token 无效或已过期/吊销";
  }
  if (code === "license_not_found") return "Token 不存在";
  if (code === "api_origin_invalid") return "服务器 IP 或端口不正确";
  if (code === "api_unavailable") {
    return "网络错误：连不上该 IP/端口，请修改上方地址后重试";
  }
  if (code === "favorite_store_failed") {
    return "本机网关异常，请确认已启动 ps5-client（网关 :3200）";
  }
  if (code === "not_found" || code === "edge_route_not_found") {
    return "边车接口未就绪，请重新加载 GameFunBoot 后再试";
  }
  if (!code && !err?.payload) {
    return "本机网关未响应，请确认边车已启动";
  }
  return code ? `登录失败：${code}` : "登录失败，请稍后重试";
}

onMounted(async () => {
  loading.value = true;
  error.value = "";
  // 先回填上次记住的地址，避免闪成部署默认 IP
  const warm = resolveServerFormDefaults({});
  if (warm.host) {
    serverHost.value = warm.host;
    serverPort.value = warm.port;
  }
  try {
    const data = await request("/api/client/bootstrap");
    const filled = resolveServerFormDefaults({
      apiOrigin: data.api_origin || "",
      defaultApiOrigin: data.default_api_origin || "",
      configured: data.configured === true || data.ready === true,
    });
    if (filled.host) {
      serverHost.value = filled.host;
      serverPort.value = filled.port;
      rememberServer(filled.host, filled.port);
    }
    deviceLabel.value = data.device_label || "";
    if (data.ready) {
      emit("ready", data);
      return;
    }
    if (data.message) error.value = data.message;
  } catch {
    if (!serverHost.value) {
      serverHost.value = "";
      serverPort.value = DEFAULT_SERVER_PORT;
    }
    error.value = "无法读取本机配置，请填写服务器 IP、端口与 Token 后登录";
  } finally {
    loading.value = false;
  }
});

async function submitPreview() {
  if (submitting.value) return;
  error.value = "";
  const host = String(serverHost.value || "").trim();
  const token = String(licenseToken.value || "").trim().toUpperCase();
  if (!host) {
    error.value = "请填写服务器 IP";
    return;
  }
  let port = Number(serverPort.value);
  if (!Number.isFinite(port) || port <= 0 || port > 65535) {
    error.value = "端口无效，请填写 1–65535";
    return;
  }
  if (!/^[A-Z0-9]{8}$/.test(token)) {
    error.value = "Token 须为 8 位字母或数字";
    return;
  }
  submitting.value = true;
  try {
    const data = await request("/api/client/login-preview", {
      method: "POST",
      body: JSON.stringify({ api_origin: buildOrigin(), token }),
    });
    licenseToken.value = token;
    preview.value = data;
    deviceLabel.value = data.device_label || deviceLabel.value;
    step.value = "confirm";
  } catch (err) {
    error.value = mapLoginError(err);
  } finally {
    submitting.value = false;
  }
}

function backToForm() {
  step.value = "form";
  preview.value = null;
  error.value = "";
}

async function confirmLogin() {
  if (confirming.value || !preview.value) return;
  error.value = "";
  confirming.value = true;
  try {
    const data = await request("/api/client/bootstrap", {
      method: "PUT",
      body: JSON.stringify({
        api_origin: buildOrigin(),
        token: preview.value.token || licenseToken.value,
      }),
    });
    rememberServer(serverHost.value, serverPort.value);
    licenseToken.value = "";
    preview.value = null;
    emit("ready", data);
  } catch (err) {
    error.value = mapLoginError(err);
  } finally {
    confirming.value = false;
  }
}
</script>

<template>
  <div class="login-gate">
    <div class="login-card">
      <div class="login-brand">
        <img class="login-icon" src="/icon.png" alt="" width="48" height="48" />
        <div>
          <h1>GameFun Store</h1>
          <p>启动登录 · 单机 Token 绑定</p>
        </div>
      </div>

      <p v-if="loading" class="login-msg">正在检查本机状态…</p>

      <form v-else-if="step === 'form'" class="login-form" @submit.prevent="submitPreview">
        <div class="host-row">
          <label class="host-field">
            服务器 IP
            <input
              v-model="serverHost"
              type="text"
              autocomplete="off"
              inputmode="decimal"
              placeholder="例如 192.168.1.1"
            />
          </label>
          <label class="port-field">
            端口
            <input
              v-model.number="serverPort"
              type="number"
              min="1"
              max="65535"
              step="1"
              autocomplete="off"
              placeholder="端口"
            />
          </label>
        </div>
        <label>
          Token
          <input
            v-model="licenseToken"
            type="text"
            autocomplete="off"
            maxlength="8"
            placeholder="8 位字母数字，例如 A3K7M9P2"
          />
        </label>
        <p v-if="deviceLabel" class="login-device">本机标识：{{ deviceLabel }}</p>
        <p class="login-hint">
          只需填写 IP、端口与 Token。下一步将校验本机与用户名，确认后再登录。
        </p>
        <p v-if="error" class="login-error">{{ error }}</p>
        <button class="login-btn" type="submit" :disabled="submitting">
          {{ submitting ? "校验中…" : "下一步：校验本机" }}
        </button>
      </form>

      <div v-else class="login-form confirm-panel">
        <p class="confirm-title">请确认本机与用户名</p>
        <dl class="confirm-list">
          <div>
            <dt>服务器</dt>
            <dd>{{ buildOrigin() }}</dd>
          </div>
          <div>
            <dt>Token</dt>
            <dd><code>{{ preview?.token || licenseToken }}</code></dd>
          </div>
          <div>
            <dt>本机</dt>
            <dd>{{ preview?.device_label || deviceLabel || "—" }}</dd>
          </div>
          <div>
            <dt>用户名</dt>
            <dd class="username">{{ preview?.username || "—" }}</dd>
          </div>
        </dl>
        <p class="login-hint">
          {{
            preview?.already_bound
              ? "本机已绑定该 Token，确认后进入商店。"
              : "确认后将把 Token 绑定到本机，并使用上方用户名。"
          }}
        </p>
        <p v-if="error" class="login-error">{{ error }}</p>
        <div class="confirm-actions">
          <button class="login-btn ghost" type="button" :disabled="confirming" @click="backToForm">
            返回修改
          </button>
          <button class="login-btn" type="button" :disabled="confirming" @click="confirmLogin">
            {{ confirming ? "登录中…" : "确认并登录" }}
          </button>
        </div>
      </div>
    </div>
  </div>
</template>

<style scoped>
.login-gate {
  position: fixed;
  inset: 0;
  z-index: 100;
  display: grid;
  place-items: center;
  padding: 24px;
  background:
    radial-gradient(ellipse 80% 60% at 50% 20%, rgba(30, 144, 255, 0.22), transparent 55%),
    #070b14;
}

.login-card {
  width: min(440px, 100%);
  border-radius: 18px;
  padding: 24px 22px 22px;
  background: rgba(14, 20, 32, 0.92);
  border: 1px solid rgba(255, 255, 255, 0.12);
  box-shadow: 0 24px 64px rgba(0, 0, 0, 0.45);
}

.login-brand {
  display: flex;
  gap: 12px;
  align-items: center;
  margin-bottom: 18px;
}

.login-icon {
  width: 48px;
  height: 48px;
  border-radius: 12px;
  object-fit: cover;
  flex-shrink: 0;
  display: block;
}

.login-brand h1 {
  margin: 0;
  font-size: 1.25rem;
  font-weight: 700;
}

.login-brand p {
  margin: 4px 0 0;
  color: rgba(255, 255, 255, 0.55);
  font-size: 0.82rem;
}

.login-form {
  display: grid;
  gap: 12px;
}

.host-row {
  display: grid;
  grid-template-columns: minmax(0, 1fr) 108px;
  gap: 10px;
}

.host-field,
.port-field,
.login-form > label {
  display: grid;
  gap: 6px;
  font-size: 0.84rem;
  color: rgba(255, 255, 255, 0.72);
}

.login-form input {
  height: 42px;
  border-radius: 10px;
  border: 1px solid rgba(255, 255, 255, 0.14);
  background: rgba(0, 0, 0, 0.35);
  color: #fff;
  padding: 0 12px;
  font: inherit;
}

.port-field input {
  text-align: center;
  -moz-appearance: textfield;
}

.port-field input::-webkit-outer-spin-button,
.port-field input::-webkit-inner-spin-button {
  -webkit-appearance: none;
  margin: 0;
}

.login-device,
.login-hint,
.login-msg {
  margin: 0;
  color: rgba(255, 255, 255, 0.5);
  font-size: 0.78rem;
  line-height: 1.45;
}

.login-error {
  margin: 0;
  color: #ff8f8f;
  font-size: 0.84rem;
}

.login-btn {
  height: 42px;
  border: 0;
  border-radius: 10px;
  background: #1e90ff;
  color: #fff;
  font-weight: 650;
  cursor: pointer;
}

.login-btn.ghost {
  background: transparent;
  border: 1px solid rgba(255, 255, 255, 0.18);
  color: rgba(255, 255, 255, 0.88);
}

.login-btn:disabled {
  opacity: 0.65;
  cursor: default;
}

.confirm-title {
  margin: 0;
  font-size: 0.95rem;
  font-weight: 650;
  color: rgba(255, 255, 255, 0.9);
}

.confirm-list {
  margin: 0;
  display: grid;
  gap: 10px;
  padding: 12px 14px;
  border-radius: 12px;
  background: rgba(0, 0, 0, 0.28);
  border: 1px solid rgba(255, 255, 255, 0.1);
}

.confirm-list > div {
  display: grid;
  grid-template-columns: 64px minmax(0, 1fr);
  gap: 10px;
  align-items: baseline;
}

.confirm-list dt {
  margin: 0;
  color: rgba(255, 255, 255, 0.45);
  font-size: 0.78rem;
}

.confirm-list dd {
  margin: 0;
  color: #fff;
  font-size: 0.88rem;
  word-break: break-all;
}

.confirm-list .username {
  font-weight: 700;
  letter-spacing: 0.02em;
  color: #7ec8ff;
}

.confirm-list code {
  font-family: ui-monospace, SFMono-Regular, Menlo, monospace;
  font-size: 0.88rem;
}

.confirm-actions {
  display: grid;
  grid-template-columns: 1fr 1.2fr;
  gap: 10px;
}
</style>
