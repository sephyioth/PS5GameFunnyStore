export const API_UNREACHABLE_EVENT = "gamefun:api-unreachable";

let unreachableNotifying = false;

function notifyApiUnreachable(detail) {
  if (typeof window === "undefined" || unreachableNotifying) return;
  unreachableNotifying = true;
  window.dispatchEvent(new CustomEvent(API_UNREACHABLE_EVENT, { detail }));
  window.setTimeout(() => {
    unreachableNotifying = false;
  }, 1500);
}

export function isApiUnavailableError(err) {
  if (!err) return false;
  if (err.payload?.error === "api_unavailable") return true;
  if (err.status === 502) return true;
  return false;
}

export function onApiUnreachable(handler) {
  if (typeof window === "undefined") return () => {};
  const listener = (event) => handler(event.detail || {});
  window.addEventListener(API_UNREACHABLE_EVENT, listener);
  return () => window.removeEventListener(API_UNREACHABLE_EVENT, listener);
}

/** 本机边车接口，失败不代表服务端离线 */
function isLocalClientPath(path) {
  const p = String(path || "").split("?")[0];
  return p === "/api/client" || p.startsWith("/api/client/");
}

export async function request(path, options = {}) {
  const { silent = false, timeoutMs = 12000, signal, ...fetchOptions } = options;
  let response;
  const controller = typeof AbortController !== "undefined" ? new AbortController() : null;
  let timer = 0;
  if (controller && timeoutMs > 0) {
    timer = window.setTimeout(() => controller.abort(), timeoutMs);
  }
  if (signal && controller) {
    if (signal.aborted) controller.abort();
    else signal.addEventListener("abort", () => controller.abort(), { once: true });
  }
  try {
    const method = String(fetchOptions.method || "GET").toUpperCase();
    const headers = { ...fetchOptions.headers };
    if (method !== "GET" && method !== "HEAD" && headers["Content-Type"] == null) {
      headers["Content-Type"] = "application/json";
    }
    response = await fetch(path, {
      cache: "no-store",
      ...fetchOptions,
      headers,
      signal: controller?.signal || signal,
    });
  } catch (networkErr) {
    const timedOut =
      networkErr?.name === "AbortError" ||
      String(networkErr?.message || "").toLowerCase().includes("abort");
    const error = new Error(timedOut ? "request_timeout" : "api_unavailable");
    error.payload = { error: timedOut ? "request_timeout" : "api_unavailable" };
    error.status = 0;
    error.cause = networkErr;
    // 上游超时/断网都视为离线；本机 /api/client/* 除外
    if (!silent && !isLocalClientPath(path)) {
      notifyApiUnreachable({ path, error });
    }
    throw error;
  } finally {
    if (timer) window.clearTimeout(timer);
  }

  let data = {};
  try {
    data = await response.json();
  } catch (parseErr) {
    if (!response.ok) {
      const error = new Error("request_failed");
      error.payload = { error: "request_failed" };
      error.status = response.status;
      throw error;
    }
    const error = new Error("invalid_json");
    error.payload = { error: "invalid_json" };
    error.status = response.status;
    error.cause = parseErr;
    throw error;
  }
  if (!response.ok) {
    const error = new Error(data.error || "request_failed");
    error.payload = data;
    error.status = response.status;
    if (!silent && isApiUnavailableError(error) && !isLocalClientPath(path)) {
      notifyApiUnreachable({ path, error });
    }
    throw error;
  }
  return data;
}
