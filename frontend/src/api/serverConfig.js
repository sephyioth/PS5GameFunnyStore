import { request } from "./http.js";

export const DEFAULT_SERVER_PORT = 31019;
const LAST_SERVER_KEY = "gamefun.last_server";

export function parseOrigin(raw, fallbackPort = DEFAULT_SERVER_PORT) {
  const text = String(raw || "").trim();
  if (!text) {
    return { host: "", port: fallbackPort };
  }
  try {
    const withProto = /^https?:\/\//i.test(text) ? text : `http://${text}`;
    const url = new URL(withProto);
    const port = url.port
      ? Number(url.port)
      : url.protocol === "https:"
        ? 443
        : fallbackPort;
    return {
      host: url.hostname || "",
      port: Number.isFinite(port) && port > 0 ? port : fallbackPort,
    };
  } catch {
    return {
      host: text.replace(/^https?:\/\//i, "").split("/")[0].split(":")[0],
      port: fallbackPort,
    };
  }
}

export function buildOrigin(host, port, fallbackPort = DEFAULT_SERVER_PORT) {
  const h = String(host || "").trim();
  let p = Number(port);
  if (!Number.isFinite(p) || p <= 0 || p > 65535) {
    p = fallbackPort;
  }
  return `http://${h}:${p}`;
}

/** 192.168.1.13 → 192.168.1.1；非 IPv4 返回空 */
export function guessLanGateway(host) {
  const text = String(host || "").trim();
  const m = text.match(/^(\d{1,3})\.(\d{1,3})\.(\d{1,3})\.(\d{1,3})$/);
  if (!m) return "";
  const octets = m.slice(1, 5).map((n) => Number(n));
  if (octets.some((n) => !Number.isFinite(n) || n < 0 || n > 255)) return "";
  return `${octets[0]}.${octets[1]}.${octets[2]}.1`;
}

export function loadRememberedServer(fallbackPort = DEFAULT_SERVER_PORT) {
  try {
    const raw = localStorage.getItem(LAST_SERVER_KEY);
    if (!raw) return { host: "", port: fallbackPort };
    const data = JSON.parse(raw);
    const host = String(data?.host || "").trim();
    let port = Number(data?.port);
    if (!Number.isFinite(port) || port <= 0 || port > 65535) port = fallbackPort;
    return { host, port };
  } catch {
    return { host: "", port: fallbackPort };
  }
}

export function rememberServer(host, port, fallbackPort = DEFAULT_SERVER_PORT) {
  const h = String(host || "").trim();
  let p = Number(port);
  if (!h) return;
  if (!Number.isFinite(p) || p <= 0 || p > 65535) p = fallbackPort;
  try {
    localStorage.setItem(LAST_SERVER_KEY, JSON.stringify({ host: h, port: p }));
  } catch {
    /* ignore quota / private mode */
  }
}

/**
 * 表单预填优先级：
 * 1) 已配置的 api_origin（且不是编译期部署默认原样）
 * 2) localStorage 记住的上次 IP/端口
 * 3) 用 default_api_origin 所在网段推算网关 .1（192.168.1.13 → .1）
 */
export function resolveServerFormDefaults({
  apiOrigin = "",
  defaultApiOrigin = "",
  configured = false,
} = {}) {
  const saved = parseOrigin(apiOrigin || "");
  const fromDefault = parseOrigin(defaultApiOrigin || "");
  const remembered = loadRememberedServer();
  const factoryDefault =
    !!saved.host &&
    !!fromDefault.host &&
    saved.host === fromDefault.host &&
    Number(saved.port || DEFAULT_SERVER_PORT) === Number(fromDefault.port || DEFAULT_SERVER_PORT);

  // 用户真实保存过的地址（排除「每次部署写进去的本机 IP」）
  if (saved.host && !factoryDefault) {
    return { host: saved.host, port: saved.port || DEFAULT_SERVER_PORT, source: "saved" };
  }
  if (remembered.host) {
    return { host: remembered.host, port: remembered.port, source: "remembered" };
  }
  // 首次 / 仅有编译默认：显示局域网网关 .1，而不是开发机 IP
  const gw = guessLanGateway(fromDefault.host || saved.host);
  if (gw) {
    return { host: gw, port: DEFAULT_SERVER_PORT, source: "gateway" };
  }
  void configured;
  return { host: "", port: DEFAULT_SERVER_PORT, source: "empty" };
}

export async function fetchApiOrigin(options = {}) {
  return request("/api/client/api-origin", { silent: true, ...options });
}

export async function saveApiOrigin(apiOrigin, options = {}) {
  return request("/api/client/api-origin", {
    method: "PUT",
    silent: true,
    body: JSON.stringify({ api_origin: apiOrigin }),
    ...options,
  });
}

export async function fetchClientSettings(options = {}) {
  return request("/api/client/settings", { silent: true, ...options });
}

export async function saveClientSettings({ apiOrigin, token }, options = {}) {
  return request("/api/client/settings", {
    method: "PUT",
    silent: true,
    body: JSON.stringify({ api_origin: apiOrigin, token: token || "" }),
    ...options,
  });
}

/** 与 LoginGate 确认登录相同：PUT bootstrap = 绑定 Token + 写入本机登录态 */
export async function completeBootstrapLogin({ apiOrigin, token }, options = {}) {
  return request("/api/client/bootstrap", {
    method: "PUT",
    silent: true,
    body: JSON.stringify({ api_origin: apiOrigin, token }),
    ...options,
  });
}

export async function fetchBootstrap(options = {}) {
  return request("/api/client/bootstrap", { silent: true, ...options });
}

/** 探测当前配置的上游是否可达（经边车/网关代理）。silent 避免重复弹框。 */
export async function probeUpstream(options = {}) {
  try {
    await request("/api/health", { silent: true, timeoutMs: 4000, ...options });
    return { ok: true };
  } catch (err) {
    return {
      ok: false,
      error: err?.payload?.error || err?.message || "api_unavailable",
    };
  }
}
