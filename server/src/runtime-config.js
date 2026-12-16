/**
 * 客户端运行时配置：服务器地址 + 本机加密绑定 device_token。
 * 数据落在 ps5-client/server/data/，换机器不会带上 secret，从而无法复用 token。
 */
import crypto from "node:crypto";
import fs from "node:fs";
import os from "node:os";
import path from "node:path";
import { fileURLToPath } from "node:url";

const currentDir = path.dirname(fileURLToPath(import.meta.url));
const dataDir = path.resolve(currentDir, "../data");
const configFile = path.join(dataDir, "client-config.json");
const deviceFile = path.join(dataDir, "device.json");

// 默认直连 Flask :31019（边车/网关会注入 x-gamefun-gateway，无需再开 31021）
const DEFAULT_API_ORIGIN =
  process.env.API_ORIGIN ?? "http://127.0.0.1:31019";

function ensureDataDir() {
  fs.mkdirSync(dataDir, { recursive: true });
}

function readJson(file, fallback) {
  try {
    if (!fs.existsSync(file)) return fallback;
    const raw = JSON.parse(fs.readFileSync(file, "utf8"));
    return raw && typeof raw === "object" ? raw : fallback;
  } catch {
    return fallback;
  }
}

function writeJson(file, data) {
  ensureDataDir();
  const tmp = `${file}.tmp`;
  fs.writeFileSync(tmp, JSON.stringify(data, null, 2));
  fs.renameSync(tmp, file);
}

function normalizeOrigin(raw) {
  let text = String(raw || "").trim();
  if (!text) return "";
  if (!/^https?:\/\//i.test(text)) {
    text = `http://${text}`;
  }
  let url;
  try {
    url = new URL(text);
  } catch {
    return "";
  }
  if (!url.hostname) return "";
  // 只填 IP 时默认 Flask :31019（客户端边车自带网关头）
  if (!url.port && url.protocol === "http:") {
    url.port = "31019";
  }
  return url.origin;
}

export function getApiOrigin() {
  const cfg = readJson(configFile, {});
  return normalizeOrigin(cfg.api_origin) || DEFAULT_API_ORIGIN;
}

export function setApiOrigin(raw) {
  const origin = normalizeOrigin(raw);
  if (!origin) {
    return { ok: false, error: "api_origin_invalid" };
  }
  const cfg = readJson(configFile, {});
  cfg.api_origin = origin;
  cfg.updated_at = new Date().toISOString();
  writeJson(configFile, cfg);
  return { ok: true, api_origin: origin };
}

export function getLicenseToken() {
  const cfg = readJson(configFile, {});
  return String(cfg.license_token || "").trim();
}

export function setLicenseToken(raw) {
  const cfg = readJson(configFile, {});
  const token = String(raw || "").trim();
  if (token) cfg.license_token = token;
  else delete cfg.license_token;
  cfg.updated_at = new Date().toISOString();
  writeJson(configFile, cfg);
  return cfg.license_token || "";
}

function deriveDeviceToken(secret, deviceId) {
  return crypto.createHmac("sha256", secret).update(`gamefun-host:${deviceId}`).digest("hex");
}

export function ensureDevice() {
  const existing = readJson(deviceFile, null);
  if (
    existing?.device_id &&
    existing?.secret &&
    existing?.device_token &&
    existing.device_token === deriveDeviceToken(existing.secret, existing.device_id)
  ) {
    return {
      device_id: existing.device_id,
      device_token: existing.device_token,
      device_label: existing.device_label || os.hostname() || "GameFun-Host",
    };
  }

  const device_id = crypto.randomUUID().replace(/-/g, "");
  const secret = crypto.randomBytes(32).toString("hex");
  const device_token = deriveDeviceToken(secret, device_id);
  const device_label = `${os.hostname() || "host"}-${os.platform()}`;
  const payload = {
    device_id,
    secret,
    device_token,
    device_label,
    created_at: new Date().toISOString(),
  };
  writeJson(deviceFile, payload);
  return {
    device_id,
    device_token,
    device_label,
  };
}

export function getDeviceHeaders() {
  const device = ensureDevice();
  return {
    "x-gamefun-device-token": device.device_token,
  };
}

export function getBootstrapPublic() {
  const cfg = readJson(configFile, {});
  const device = ensureDevice();
  return {
    api_origin: normalizeOrigin(cfg.api_origin) || "",
    default_api_origin: DEFAULT_API_ORIGIN,
    device_id: device.device_id,
    device_label: device.device_label,
    configured: Boolean(normalizeOrigin(cfg.api_origin)),
  };
}
