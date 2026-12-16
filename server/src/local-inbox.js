import express from "express";
import fs from "node:fs";
import http from "node:http";
import https from "node:https";
import path from "node:path";
import { createDownloadController, TEMP_SUFFIX, buildPaths } from "./download-worker.js";
import { getStorage } from "./local-storage.js";
import { getApiOrigin, getDeviceHeaders } from "./runtime-config.js";
import { reinstallFailedAddons } from "./ps5-install.js";

const GATEWAY_SECRET = process.env.GATEWAY_SECRET ?? "gamefun-local-gateway";

function emptyQueue() {
  return { items: [] };
}

function emptyNotes() {
  return { items: [] };
}

function emptyFavorites() {
  return { activeLicenseId: null, users: {} };
}

function readJson(file, fallback) {
  try {
    if (!fs.existsSync(file)) return fallback();
    const data = JSON.parse(fs.readFileSync(file, "utf8"));
    if (!data || typeof data !== "object") return fallback();
    if (!Array.isArray(data.items)) data.items = [];
    return data;
  } catch {
    return fallback();
  }
}

function writeJson(file, data) {
  fs.mkdirSync(path.dirname(file), { recursive: true });
  const tmp = `${file}.tmp`;
  fs.writeFileSync(tmp, JSON.stringify(data, null, 2));
  fs.renameSync(tmp, file);
}

function nowIso() {
  return new Date().toISOString();
}

function makeId(prefix) {
  return `${prefix}_${Date.now().toString(36)}_${Math.random().toString(36).slice(2, 8)}`;
}

function unreadCount(notes) {
  return (notes.items || []).filter((item) => !item.read).length;
}

function activeCount(queue) {
  return (queue.items || []).filter((item) =>
    ["queued", "downloading", "paused", "waiting_channel"].includes(item.status),
  ).length;
}

/** 仅已下载并安装完成的任务可清除 */
function isClearableDownload(item) {
  if (!item || item.status !== "done") return false;
  if (item.install_ok === true) return true;
  if (item.install_ok === false) return false;
  const msg = String(item.install_message || "");
  if (/本体已安装/.test(msg)) return true;
  if (/失败|无法|不存在|failed/i.test(msg)) return false;
  if (/已安装|已就位|已迁移|下载完成/.test(msg)) return true;
  return !msg;
}

function readFavorites(favoritesFile) {
  try {
    if (!fs.existsSync(favoritesFile)) return emptyFavorites();
    const data = JSON.parse(fs.readFileSync(favoritesFile, "utf8"));
    if (!data || typeof data !== "object") return emptyFavorites();
    if (!data.users || typeof data.users !== "object") data.users = {};
    return data;
  } catch {
    return emptyFavorites();
  }
}

function activeLicenseToken(favoritesFile) {
  const state = readFavorites(favoritesFile);
  if (!state.activeLicenseId) return "";
  const user = state.users[String(state.activeLicenseId)];
  return user?.token || "";
}

function cloud(method, pathname, { token, body, userAgent } = {}) {
  return new Promise((resolve) => {
    let settled = false;
    const finish = (value) => {
      if (settled) return;
      settled = true;
      resolve(value);
    };
    let target;
    try {
      target = new URL(pathname, getApiOrigin());
    } catch {
      finish({ ok: false, status: 0, data: { error: "api_unavailable" } });
      return;
    }
    const payload = body == null ? null : JSON.stringify(body);
    const headers = {
      accept: "application/json",
      "x-gamefun-gateway": GATEWAY_SECRET,
      "user-agent": userAgent || "GameFun-PS5Client/1.0",
    };
    if (token) {
      headers["x-gamefun-license"] = token;
      Object.assign(headers, getDeviceHeaders());
    }
    if (payload) {
      headers["content-type"] = "application/json";
      headers["content-length"] = Buffer.byteLength(payload);
    }
    const transport = target.protocol === "https:" ? https : http;
    const req = transport.request(
      {
        protocol: target.protocol,
        hostname: target.hostname,
        port: target.port,
        path: `${target.pathname}${target.search}`,
        method,
        headers,
      },
      (res) => {
        const chunks = [];
        res.on("data", (chunk) => chunks.push(chunk));
        res.on("end", () => {
          const text = Buffer.concat(chunks).toString("utf8");
          let data = {};
          try {
            data = text ? JSON.parse(text) : {};
          } catch {
            data = { error: "api_unavailable" };
          }
          finish({ ok: res.statusCode >= 200 && res.statusCode < 300, status: res.statusCode, data });
        });
      },
    );
    req.on("error", () => finish({ ok: false, status: 0, data: { error: "api_unavailable" } }));
    req.setTimeout(8000, () => {
      req.destroy();
      finish({ ok: false, status: 0, data: { error: "api_unavailable" } });
    });
    if (payload) req.write(payload);
    req.end();
  });
}

async function fetchCloudNotes(favoritesFile, userAgent) {
  const token = activeLicenseToken(favoritesFile);
  if (!token) return { unread: 0, notifications: [] };
  const result = await cloud("GET", "/api/notifications?limit=50", { token, userAgent });
  if (!result.ok) return { unread: 0, notifications: [] };
  return {
    unread: Number(result.data?.unread || 0),
    notifications: Array.isArray(result.data?.notifications) ? result.data.notifications : [],
  };
}

function mergeNotes(localItems, cloudItems) {
  const byId = new Map();
  for (const item of cloudItems || []) {
    if (!item?.id) continue;
    byId.set(String(item.id), {
      ...item,
      type: item.type || item.kind || "system",
      read: Boolean(item.read),
    });
  }
  for (const item of localItems || []) {
    const id = String(item.id || "");
    if (!id || id.startsWith("cloud-")) continue;
    byId.set(id, item);
  }
  return [...byId.values()].sort((a, b) => {
    const ta = Date.parse(a.created_at || 0) || 0;
    const tb = Date.parse(b.created_at || 0) || 0;
    return tb - ta;
  });
}

function pushNote(notesFile, note) {
  const data = readJson(notesFile, emptyNotes);
  data.items = [
    {
      id: makeId("nt"),
      type: note.type || "system",
      title: String(note.title || "").slice(0, 120),
      body: String(note.body || "").slice(0, 500),
      read: false,
      created_at: nowIso(),
      href: note.href || "",
    },
    ...(data.items || []),
  ].slice(0, 100);
  writeJson(notesFile, data);
  return data;
}

function ensureCapacityNotes(notesFile, storagePrefFile) {
  let storage;
  try {
    storage = getStorage(storagePrefFile);
  } catch {
    return readJson(notesFile, emptyNotes);
  }
  const data = readJson(notesFile, emptyNotes);
  const day = new Date().toISOString().slice(0, 10);
  const tight = (storage.targets || []).filter((target) => {
    if (!target.present || !target.total_bytes) return false;
    return Number(target.free_bytes) / Number(target.total_bytes) < 0.1;
  });
  for (const target of tight) {
    const key = `capacity:${target.id}:${day}`;
    if ((data.items || []).some((item) => item.dedupe === key)) continue;
    data.items.unshift({
      id: makeId("nt"),
      type: "capacity",
      title: `${target.label}空间紧张`,
      body: `剩余约 ${target.free_gb} GB。安装前请先清理旧游戏或文件，再回来下载。`,
      read: false,
      created_at: nowIso(),
      href: "/downloads",
      dedupe: key,
    });
  }
  data.items = (data.items || []).slice(0, 100);
  writeJson(notesFile, data);
  return data;
}

function progressForStatus(status) {
  if (status === "done") return 100;
  if (status === "downloading") return 35;
  if (status === "paused") return 0;
  if (status === "waiting_channel") return 0;
  if (status === "queued") return 0;
  if (status === "failed" || status === "cancelled") return 0;
  return 0;
}

function enqueueDownload(queueFile, notesFile, item) {
  const data = readJson(queueFile, emptyQueue);
  const gameId = Number(item.game_id) || 0;
  const existing =
    gameId > 0
      ? (data.items || []).find((row) => Number(row.game_id) === gameId)
      : null;
  if (existing) {
    const active = ["queued", "downloading", "paused", "waiting_channel"].includes(
      existing.status,
    );
    if (active) {
      // 同一游戏只保留一条进行中任务
      return existing;
    }
    // 已结束的旧任务让位给新入队
    data.items = (data.items || []).filter((row) => Number(row.game_id) !== gameId);
  }
  const status = item.status || "queued";
  const sourceUrl = String(item.source_url || "").trim();
  const installPath = String(item.install_path || "").trim();
  let tempPath = String(item.temp_path || "").trim();
  let finalPath = String(item.final_path || "").trim();
  // 入队即写出完整落库路径（目录 + 文件名），避免队列页只显示文件夹
  if (installPath && (!tempPath || !finalPath)) {
    const paths = buildPaths(installPath, sourceUrl, item.title);
    tempPath = tempPath || paths.tempPath;
    finalPath = finalPath || paths.finalPath;
  }
  const row = {
    id: makeId("dl"),
    game_id: gameId || item.game_id,
    title: String(item.title || `游戏 #${item.game_id}`).slice(0, 200),
    cover_url: String(item.cover_url || "").slice(0, 500),
    size_mb: Math.max(Number(item.size_mb) || 0, 0),
    package_format: String(item.package_format || "").slice(0, 64),
    target_id: item.target_id,
    target_label: item.target_label,
    install_path: installPath,
    source_url: sourceUrl,
    // NAS 源内容通道：本地路径不可达（PC 无 SMB）时走 manifest + content/file 流
    content_base: String(item.content_base || "").slice(0, 200),
    content_origin: String(item.content_origin || "").slice(0, 200),
    // 重新安装标记（详情页「重新安装」入口 → exFAT 重装清旧目录）
    was_installed: item.was_installed === true,
    title_ids: Array.isArray(item.title_ids) ? item.title_ids.slice(0, 8) : [],
    temp_path: tempPath,
    final_path: finalPath,
    temp_suffix: TEMP_SUFFIX,
    resume_supported: Boolean(item.resume_supported),
    cloud_id: item.cloud_id || null,
    bytes_done: Math.max(Number(item.bytes_done) || 0, 0),
    bytes_total: (() => {
      const explicit = Math.max(Number(item.bytes_total) || 0, 0);
      if (explicit > 0) return explicit;
      const sizeMb = Math.max(Number(item.size_mb) || 0, 0);
      return sizeMb > 0 ? Math.round(sizeMb * 1024 * 1024) : 0;
    })(),
    etag: String(item.etag || ""),
    speed_bps: 0,
    eta_seconds: null,
    status,
    progress: Number.isFinite(Number(item.progress))
      ? Math.min(100, Math.max(0, Number(item.progress)))
      : progressForStatus(status),
    error: item.error || "",
    created_at: nowIso(),
    updated_at: nowIso(),
  };
  // 再保险：写入前按 game_id 去重
  const rest = (data.items || []).filter((it) => Number(it.game_id) !== Number(row.game_id));
  data.items = [row, ...rest].slice(0, 100);
  writeJson(queueFile, data);
  pushNote(notesFile, {
    type: "download",
    title: row.status === "waiting_channel" ? "已加入下载队列" : "开始下载",
    body: `《${row.title}》→ ${row.final_path || row.install_path || row.target_label}（临时 ${TEMP_SUFFIX}，支持断点续传）`,
    href: "/downloads",
  });
  return row;
}

function createInboxRouter({ queueFile, notesFile, storagePrefFile, favoritesFile }) {
  const router = express.Router();
  router.use(express.json({ limit: "64kb" }));

  const readQueue = () => readJson(queueFile, emptyQueue);
  const writeQueue = (data) => writeJson(queueFile, data);
  const worker = createDownloadController({
    queueFile,
    notesFile,
    favoritesFile,
    readQueue,
    writeQueue,
    pushNote: (file, note) => pushNote(file, note),
  });

  // 启动后尝试续传未完成任务（含 .gamefun 半成品）
  setTimeout(() => {
    try {
      worker.resumePending();
    } catch (error) {
      console.error("resume pending downloads failed", error);
    }
  }, 1500);

  async function mergedNotifications(req) {
    const local = ensureCapacityNotes(notesFile, storagePrefFile);
    const cloud = await fetchCloudNotes(favoritesFile, req.headers["user-agent"]);
    const items = mergeNotes(local.items || [], cloud.notifications || []);
    const unread = items.filter((item) => !item.read).length;
    return { unread, notifications: items, cloud_unread: cloud.unread };
  }

  router.get("/inbox/summary", async (req, res) => {
    try {
      const notes = await mergedNotifications(req);
      const queue = readQueue();
      res.json({
        notifications_unread: notes.unread,
        downloads_active: activeCount(queue),
      });
    } catch (error) {
      console.error("inbox summary failed", error);
      res.status(500).json({ error: "inbox_failed" });
    }
  });

  router.get("/notifications", async (req, res) => {
    try {
      const notes = await mergedNotifications(req);
      res.json({
        unread: notes.unread,
        notifications: notes.notifications,
      });
    } catch (error) {
      console.error("notifications failed", error);
      res.status(500).json({ error: "inbox_failed" });
    }
  });

  router.post("/notifications/read-all", async (req, res) => {
    try {
      const notes = readJson(notesFile, emptyNotes);
      notes.items = (notes.items || []).map((item) => ({ ...item, read: true }));
      writeJson(notesFile, notes);
      const token = activeLicenseToken(favoritesFile);
      if (token) {
        await cloud("POST", "/api/notifications/read-all", {
          token,
          body: {},
          userAgent: req.headers["user-agent"],
        });
      }
      const merged = await mergedNotifications(req);
      res.json({ unread: merged.unread, notifications: merged.notifications });
    } catch (error) {
      console.error("notifications read-all failed", error);
      res.status(500).json({ error: "inbox_failed" });
    }
  });

  router.post("/notifications/:id/read", async (req, res) => {
    try {
      const id = String(req.params.id || "");
      const notes = readJson(notesFile, emptyNotes);
      notes.items = (notes.items || []).map((item) =>
        item.id === id ? { ...item, read: true } : item,
      );
      writeJson(notesFile, notes);

      if (id.startsWith("cloud-")) {
        const cloudId = Number(id.slice("cloud-".length));
        const token = activeLicenseToken(favoritesFile);
        if (token && Number.isFinite(cloudId) && cloudId > 0) {
          await cloud("POST", `/api/notifications/${cloudId}/read`, {
            token,
            body: {},
            userAgent: req.headers["user-agent"],
          });
        }
      }

      const merged = await mergedNotifications(req);
      res.json({ unread: merged.unread, notifications: merged.notifications });
    } catch (error) {
      console.error("notification read failed", error);
      res.status(500).json({ error: "inbox_failed" });
    }
  });

  router.get("/downloads", (_req, res) => {
    try {
      const queue = readQueue();
      const items = (queue.items || []).map((item) => ({
        ...item,
        temp_suffix: item.temp_suffix || TEMP_SUFFIX,
        progress: Number.isFinite(Number(item.progress))
          ? Math.min(100, Math.max(0, Math.round(Number(item.progress))))
          : progressForStatus(item.status),
      }));
      res.json({
        active: activeCount(queue),
        temp_suffix: TEMP_SUFFIX,
        resume: true,
        items,
      });
    } catch (error) {
      console.error("downloads list failed", error);
      res.status(500).json({ error: "queue_failed" });
    }
  });

  router.post("/downloads/:id/pause", (req, res) => {
    try {
      const result = worker.pauseItem(req.params.id);
      if (!result.ok) {
        const code = result.error === "queue_item_not_found" ? 404 : 400;
        res.status(code).json(result);
        return;
      }
      res.json({ ...result, temp_suffix: TEMP_SUFFIX });
    } catch (error) {
      console.error("download pause failed", error);
      res.status(500).json({ error: "queue_failed" });
    }
  });

  router.post("/downloads/:id/cancel", (req, res) => {
    try {
      const result = worker.cancelItem(req.params.id);
      if (!result.ok) {
        const code = result.error === "queue_item_not_found" ? 404 : 400;
        res.status(code).json(result);
        return;
      }
      res.json({ ...result, temp_suffix: TEMP_SUFFIX });
    } catch (error) {
      console.error("download cancel failed", error);
      res.status(500).json({ error: "queue_failed" });
    }
  });

  router.post("/downloads/:id/resume", (req, res) => {
    try {
      const queue = readQueue();
      const hit = (queue.items || []).find((item) => item.id === req.params.id);
      if (!hit) {
        res.status(404).json({ error: "queue_item_not_found" });
        return;
      }
      if (!hit.source_url && !hit.content_base && !hit.game_id) {
        res.status(400).json({ error: "download_not_configured" });
        return;
      }
      if (!["paused", "failed", "waiting_channel", "queued"].includes(hit.status)) {
        res.status(400).json({ error: "not_resumable", status: hit.status });
        return;
      }
      worker.updateItem(hit.id, { status: "queued", error: "", speed_bps: 0, eta_seconds: null });
      worker.pumpQueue();
      res.json({ started: true, id: hit.id, resume: true, temp_suffix: TEMP_SUFFIX });
    } catch (error) {
      console.error("download resume failed", error);
      res.status(500).json({ error: "queue_failed" });
    }
  });

  router.post("/downloads/:id/reinstall-addons", async (req, res) => {
    try {
      const queue = readQueue();
      const hit = (queue.items || []).find((item) => item.id === req.params.id);
      if (!hit) {
        res.status(404).json({ error: "queue_item_not_found" });
        return;
      }
      if (hit.status !== "done" || hit.install_ok !== true) {
        res.status(400).json({ error: "addons_reinstall_requires_main_ok" });
        return;
      }
      if (!String(hit.addon_fail_paths || "").trim()) {
        res.status(400).json({ error: "no_addon_failures" });
        return;
      }
      worker.updateItem(hit.id, { install_message: "正在重装 DLC/插件…" });
      const result = await reinstallFailedAddons(hit);
      if (!result.ok && result.error) {
        const code = result.error === "no_addon_failures" ? 400 : 500;
        res.status(code).json(result);
        return;
      }
      const latest =
        worker.updateItem(hit.id, {
          install_ok: true,
          install_message: String(result.message || "").slice(0, 500),
          addon_fail_reason: String(result.addon_fail_reason || "").slice(0, 500),
          addon_fail_paths: String(result.addon_fail_paths || "").slice(0, 1600),
        }) || hit;
      res.json({
        ok: true,
        tried: result.tried || 0,
        installed: result.installed || 0,
        remaining: result.remaining || 0,
        item: latest,
        temp_suffix: TEMP_SUFFIX,
      });
    } catch (error) {
      console.error("download reinstall-addons failed", error);
      res.status(500).json({ error: "queue_failed" });
    }
  });

  router.post("/downloads/kick", (req, res) => {
    try {
      worker.pumpQueue();
      res.json({ ok: true, kicked: true, active: activeCount(readQueue()), temp_suffix: TEMP_SUFFIX });
    } catch (error) {
      console.error("downloads kick failed", error);
      res.status(500).json({ error: "queue_failed" });
    }
  });

  router.post("/downloads/clear-finished", (req, res) => {
    try {
      const queue = readQueue();
      const before = queue.items || [];
      const kept = [];
      let removed = 0;
      for (const item of before) {
        if (isClearableDownload(item)) {
          removed += 1;
          continue;
        }
        kept.push(item);
      }
      queue.items = kept;
      writeQueue(queue);
      res.json({
        removed,
        active: activeCount(queue),
        items: queue.items,
        temp_suffix: TEMP_SUFFIX,
      });
    } catch (error) {
      console.error("downloads clear-finished failed", error);
      res.status(500).json({ error: "queue_failed" });
    }
  });

  router.delete("/downloads/:id", (req, res) => {
    try {
      const queue = readQueue();
      const before = queue.items || [];
      const hit = before.find((item) => item.id === req.params.id);
      if (!hit) {
        res.status(404).json({ error: "queue_item_not_found" });
        return;
      }
      if (!isClearableDownload(hit)) {
        res.status(400).json({ error: "not_clearable" });
        return;
      }
      // 可选：删除半成品 .gamefun
      if (hit.temp_path && String(hit.temp_path).endsWith(TEMP_SUFFIX) && fs.existsSync(hit.temp_path)) {
        try {
          fs.unlinkSync(hit.temp_path);
        } catch {
          /* keep */
        }
      }
      queue.items = before.filter((item) => item.id !== req.params.id);
      writeQueue(queue);
      res.json({
        removed: true,
        active: activeCount(queue),
        items: queue.items,
        temp_suffix: TEMP_SUFFIX,
      });
    } catch (error) {
      console.error("downloads delete failed", error);
      res.status(500).json({ error: "queue_failed" });
    }
  });

  return { router, worker, enqueueDownload: (item) => enqueueDownload(queueFile, notesFile, item) };
}

export { createInboxRouter, enqueueDownload, pushNote, TEMP_SUFFIX };
