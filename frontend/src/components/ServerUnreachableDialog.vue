<script setup>
import { nextTick, onMounted, ref, watch } from "vue";
import {
  DEFAULT_SERVER_PORT,
  buildOrigin,
  fetchApiOrigin,
  parseOrigin,
  probeUpstream,
  saveApiOrigin,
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
const hostInput = ref(null);

async function loadCurrent() {
  loading.value = true;
  error.value = "";
  try {
    const data = await fetchApiOrigin();
    const origin = data.api_origin || "";
    const parsed = parseOrigin(origin);
    // 只带出当前值供修改；没有则留空，由用户自行填写
    serverHost.value = parsed.host || "";
    serverPort.value = parsed.port || DEFAULT_SERVER_PORT;
  } catch {
    serverHost.value = "";
    serverPort.value = DEFAULT_SERVER_PORT;
  } finally {
    loading.value = false;
    await nextTick();
    hostInput.value?.focus?.();
    hostInput.value?.select?.();
  }
}

watch(
  () => props.open,
  (visible) => {
    if (!visible) return;
    error.value = "";
    loadCurrent();
  },
);

onMounted(() => {
  if (props.open) loadCurrent();
});

function dismiss() {
  emit("close");
}

async function submitChange() {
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
  saving.value = true;
  try {
    const origin = buildOrigin(host, port);
    const saved = await saveApiOrigin(origin);
    const probe = await probeUpstream();
    if (!probe.ok) {
      error.value = `已保存，但仍访问不到 ${origin}/api/health，请确认该服务已启动`;
      return;
    }
    emit("updated", { api_origin: saved.api_origin || origin });
    emit("close");
  } catch (err) {
    const code = err?.payload?.error;
    if (code === "api_origin_invalid") {
      error.value = "服务器 IP 或端口不正确";
    } else {
      error.value = "保存失败，请稍后重试";
    }
  } finally {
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
    aria-labelledby="srv-dialog-title"
  >
    <div class="srv-card">
      <h2 id="srv-dialog-title">网络错误</h2>
      <p class="srv-msg">无法访问服务端，请重新填写 IP 和端口。</p>

      <form class="srv-form" @submit.prevent="submitChange">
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
        <p class="srv-hint">填写服务端实际 IP/端口；保存后会探测该地址是否可达。</p>
        <p v-if="error" class="srv-error">{{ error }}</p>
        <div class="srv-actions">
          <button type="button" class="srv-btn ghost" :disabled="saving" @click="dismiss">
            稍后
          </button>
          <button type="submit" class="srv-btn" :disabled="loading || saving">
            {{ saving ? "保存中…" : "保存并重试" }}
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
  backdrop-filter: blur(6px);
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
  -moz-appearance: textfield;
}

.srv-port input::-webkit-outer-spin-button,
.srv-port input::-webkit-inner-spin-button {
  -webkit-appearance: none;
  margin: 0;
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
