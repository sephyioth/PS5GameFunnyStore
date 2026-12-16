<script setup>
import { nextTick, onBeforeUnmount, onMounted, ref } from "vue";
import { useRouter } from "vue-router";
import {
  DEFAULT_SERVER_PORT,
  buildOrigin,
  completeBootstrapLogin,
  fetchApiOrigin,
  fetchClientSettings,
  rememberServer,
  resolveServerFormDefaults,
  probeUpstream,
  saveApiOrigin,
} from "../api/serverConfig.js";

defineOptions({ name: "OfflineSettingsView" });

const router = useRouter();
const loading = ref(true);
const saving = ref(false);
const error = ref("");
const serverHost = ref("");
const serverPort = ref(DEFAULT_SERVER_PORT);
const licenseToken = ref("");
const hostInput = ref(null);
let abortCtrl = null;

function mapError(err, origin = "", stage = "") {
  const code = err?.payload?.error;
  const where = origin ? `（${origin}）` : "";
  if (code === "request_timeout") {
    if (stage === "local") {
      return "本机边车无响应（常见于 PS5 旧进程占口）。请重启主机后重新加载 GameFunBoot，再试保存";
    }
    if (stage === "probe") {
      return `已写入地址，但探测 ${origin || "服务器"} 超时。IP 若确认无误，请检查 NAS :31019 是否可达，或先留空 Token 再保存`;
    }
    if (stage === "bind") {
      return `地址可能已保存，但 Token 绑定超时${where}。可先留空 Token，只保存 IP/端口`;
    }
    return `连接超时${where}`;
  }
  if (code === "license_bound_elsewhere") {
    const label = err?.payload?.bound_device?.device_label || "其他主机";
    return `服务器地址可用，但该 Token 已在「${label}」登录。可先留空 Token 进入商店，或管理员解绑后再绑`;
  }
  if (code === "license_missing") return "Token 须为 8 位字母或数字";
  if (code === "license_not_found" || code === "license_invalid") return "Token 无效";
  if (code === "api_origin_invalid") return "服务器 IP 或端口不正确";
  if (code === "bot_user_agent_blocked") {
    return "Token 绑定被服务端拦截（UA）。地址若已探测成功可留空 Token 进入商店";
  }
  if (code === "device_token_invalid") {
    return "本机设备凭证无效，请留空 Token 先进入商店，或重新登录绑定";
  }
  if (code === "api_unavailable") {
    return stage === "bind"
      ? `地址已通，但 Token 绑定失败（服务暂时不可用）${where}。可留空 Token 进入商店`
      : `地址已保存，但连不上该服务器${where}`;
  }
  if (code === "bind_failed") return `Token 绑定失败${where}。可留空 Token 进入商店`;
  return err?.payload?.error ? `失败：${err.payload.error}` : "保存失败，请稍后重试";
}

function cancelPending() {
  if (abortCtrl) {
    abortCtrl.abort();
    abortCtrl = null;
  }
}

async function loadCurrent() {
  cancelPending();
  error.value = "";
  // 先用本机记住的地址铺表，避免一进来空白或被部署默认 IP 盖掉
  const remembered = resolveServerFormDefaults({});
  if (remembered.host) {
    serverHost.value = remembered.host;
    serverPort.value = remembered.port;
  }
  loading.value = false;
  await nextTick();
  hostInput.value?.focus?.();

  abortCtrl = typeof AbortController !== "undefined" ? new AbortController() : null;
  const signal = abortCtrl?.signal;
  try {
    const [data, originInfo] = await Promise.all([
      fetchClientSettings({ timeoutMs: 2000, signal }),
      fetchApiOrigin({ timeoutMs: 2000, signal }).catch(() => ({})),
    ]);
    const filled = resolveServerFormDefaults({
      apiOrigin: data.api_origin || originInfo.api_origin || "",
      defaultApiOrigin: originInfo.default_api_origin || data.default_api_origin || "",
      configured:
        originInfo.configured === true ||
        data.configured === true ||
        !!String(data.api_origin || originInfo.api_origin || "").trim(),
    });
    if (filled.host) {
      serverHost.value = filled.host;
      serverPort.value = filled.port;
      rememberServer(filled.host, filled.port);
    }
    licenseToken.value = String(data.token || "");
  } catch {
    /* 离线时读失败也允许手填；已用 localStorage / 网关兜底 */
  } finally {
    abortCtrl = null;
  }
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
  saving.value = true;
  const origin = buildOrigin(host, port);

  try {
    // 1) 只写本机地址（不经过 NAS）；同时记住 IP/端口，下次离线页直接回填
    try {
      await saveApiOrigin(origin, { timeoutMs: 3000 });
      rememberServer(host, port);
    } catch (err) {
      error.value = mapError(err, origin, "local");
      return;
    }

    // 2) 探活：IP 对不对看 /api/health（与 Token 无关）
    const probe = await probeUpstream({ timeoutMs: 4000 });
    if (!probe.ok) {
      const pe = probe.error || "";
      error.value =
        pe === "request_timeout"
          ? mapError({ payload: { error: "request_timeout" } }, origin, "probe")
          : `地址已写入，但访问不到 ${origin}/api/health。请确认端口是 31019（不是 31021）且 NAS 防火墙已放行`;
      return;
    }

    // 3) 有 Token：走与 LoginGate 相同的 PUT /api/client/bootstrap（绑定 + 登录态）
    //    无 Token：只保存地址，回首页后由 LoginGate 补登录，勿假装已 ready
    if (token) {
      try {
        await completeBootstrapLogin({ apiOrigin: origin, token }, { timeoutMs: 10000 });
      } catch (err) {
        error.value = mapError(err, origin, "bind");
        // 地址已通但登录失败：回首页走 LoginGate，不强制进商店
        window.dispatchEvent(
          new CustomEvent("gamefun:server-updated", { detail: { loginRequired: true } }),
        );
        await router.replace("/");
        return;
      }
    }

    window.dispatchEvent(
      new CustomEvent("gamefun:server-updated", {
        detail: { loginRequired: !token },
      }),
    );
    await router.replace("/");
  } catch (err) {
    error.value = mapError(err, origin, "probe");
  } finally {
    saving.value = false;
  }
}

onMounted(loadCurrent);
onBeforeUnmount(cancelPending);
</script>

<template>
  <section class="offline-page">
    <div class="offline-card">
      <p class="offline-badge">离线</p>
      <h1>无法连接服务器</h1>
      <p class="offline-msg">请检查并修改服务器 IP / 端口。保存成功且连通后会自动回到商店。</p>

      <form class="offline-form" @submit.prevent="submit">
        <div class="offline-host-row">
          <label class="offline-field">
            服务器 IP
            <input
              ref="hostInput"
              v-model="serverHost"
              type="text"
              autocomplete="off"
              inputmode="decimal"
              placeholder="例如 192.168.1.1"
              :disabled="loading || saving"
            />
          </label>
          <label class="offline-field offline-port">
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
        <label class="offline-field">
          Token（可选）
          <input
            v-model="licenseToken"
            type="text"
            autocomplete="off"
            maxlength="8"
            placeholder="8 位字母或数字"
            :disabled="loading || saving"
          />
        </label>
        <p class="offline-hint">
          NAS 填 IP + 端口 31019。先可留空 Token，只验证地址连通；绑定失败也不会挡住进商店。
        </p>
        <p v-if="error" class="offline-error">{{ error }}</p>
        <button type="submit" class="offline-btn" :disabled="loading || saving">
          {{ saving ? "保存并重试…" : loading ? "读取中…" : "保存并重试" }}
        </button>
      </form>
    </div>
  </section>
</template>

<style scoped>
.offline-page {
  min-height: 100vh;
  min-height: 100dvh;
  display: grid;
  place-items: center;
  padding: 32px 20px;
  background:
    radial-gradient(ellipse 55% 40% at 78% 8%, rgba(120, 170, 255, 0.12), transparent 60%),
    linear-gradient(165deg, #121826 0%, #070b14 55%, #05070d 100%);
  color: #fff;
}

.offline-card {
  width: min(440px, 100%);
  border-radius: 18px;
  padding: 28px 22px 22px;
  background: rgba(14, 20, 32, 0.96);
  border: 1px solid rgba(255, 255, 255, 0.12);
  box-shadow: 0 24px 64px rgba(0, 0, 0, 0.45);
}

.offline-badge {
  display: inline-block;
  margin: 0 0 12px;
  padding: 4px 10px;
  border-radius: 999px;
  background: rgba(255, 143, 143, 0.14);
  color: #ffb0b0;
  font-size: 0.75rem;
  font-weight: 650;
  letter-spacing: 0.04em;
}

.offline-card h1 {
  margin: 0 0 8px;
  font-size: 1.35rem;
  font-weight: 700;
}

.offline-msg,
.offline-hint {
  margin: 0 0 18px;
  color: rgba(255, 255, 255, 0.62);
  font-size: 0.9rem;
  line-height: 1.5;
}

.offline-form {
  display: grid;
  gap: 12px;
}

.offline-host-row {
  display: grid;
  grid-template-columns: minmax(0, 1fr) 108px;
  gap: 10px;
}

.offline-field {
  display: grid;
  gap: 6px;
  font-size: 0.84rem;
  color: rgba(255, 255, 255, 0.72);
}

.offline-field input {
  height: 42px;
  border-radius: 10px;
  border: 1px solid rgba(255, 255, 255, 0.14);
  background: rgba(0, 0, 0, 0.35);
  color: #fff;
  padding: 0 12px;
  font: inherit;
}

.offline-field input:focus {
  outline: none;
  border-color: rgba(30, 144, 255, 0.85);
  box-shadow: 0 0 0 2px rgba(30, 144, 255, 0.25);
}

.offline-port input {
  text-align: center;
}

.offline-error {
  margin: 0;
  color: #ff8f8f;
  font-size: 0.84rem;
}

.offline-btn {
  height: 44px;
  border: 0;
  border-radius: 10px;
  background: #1e90ff;
  color: #fff;
  font-weight: 650;
  cursor: pointer;
}

.offline-btn:disabled {
  opacity: 0.65;
  cursor: default;
}
</style>
