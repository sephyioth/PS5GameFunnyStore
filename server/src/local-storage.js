import express from "express";
import fs from "node:fs";
import http from "node:http";
import https from "node:https";
import os from "node:os";
import path from "node:path";

import { getApiOrigin } from "./runtime-config.js";

const GATEWAY_SECRET = process.env.GATEWAY_SECRET ?? "gamefun-local-gateway";

const PS5_INTERNAL = "/data/homebrew";
const PS5_EXTERNAL = "/mnt/ext1";
const PS5_EXFAT = () => String(process.env.PS5_EXFAT_DIR || "").trim() || "/mnt/usb0/exFAT";

function emptyBytes() {
  return {
    present: false,
    total_bytes: 0,
    used_bytes: 0,
    free_bytes: 0,
    total_gb: 0,
    used_gb: 0,
    free_gb: 0,
    used_ratio: 0,
  };
}

function toGb(bytes) {
  return Math.round((Number(bytes) / (1024 ** 3)) * 100) / 100;
}

function probePath(rootPath) {
  try {
    if (!fs.existsSync(rootPath)) return { path: rootPath, ...emptyBytes() };
    const st = fs.statfsSync(rootPath);
    const block = Number(st.bsize) || 0;
    const total = Number(st.blocks) * block;
    const free = Number(st.bavail) * block;
    const used = Math.max(total - free, 0);
    return {
      path: rootPath,
      present: true,
      total_bytes: total,
      used_bytes: used,
      free_bytes: free,
      total_gb: toGb(total),
      used_gb: toGb(used),
      free_gb: toGb(free),
      used_ratio: total > 0 ? Math.round((used / total) * 10000) / 10000 : 0,
    };
  } catch {
    return { path: rootPath, ...emptyBytes() };
  }
}

function resolveMode() {
  const forced = String(process.env.PS5_CLIENT_STORAGE_MODE || "").trim().toLowerCase();
  if (forced === "ps5" || forced === "pc") return forced;
  if (
    fs.existsSync(PS5_INTERNAL) ||
    fs.existsSync(PS5_EXTERNAL) ||
    fs.existsSync("/mnt/usb0")
  ) {
    return "ps5";
  }
  return "pc";
}

function pcDownloadDir() {
  const configured = String(process.env.PS5_CLIENT_DOWNLOAD_DIR || "").trim();
  if (configured) return path.resolve(configured);
  return path.join(os.homedir(), "Downloads");
}

function ensureDir(dirPath) {
  try {
    fs.mkdirSync(dirPath, { recursive: true });
    return true;
  } catch {
    return false;
  }
}

function buildTargets(mode) {
  if (mode === "ps5") {
    const exfatPath = PS5_EXFAT();
    ensureDir(exfatPath);
    return [
      {
        id: "internal",
        kind: "internal",
        label: "内置硬盘",
        hint: "PKG/FPKG 经 Pkgmanager(:8844) 安装到 homebrew",
        install_path: PS5_INTERNAL,
        ...probePath(PS5_INTERNAL),
      },
      {
        id: "external",
        kind: "external",
        label: "外置硬盘",
        hint: "安装到 mnt/ext1/ 根目录",
        install_path: PS5_EXTERNAL,
        ...probePath(PS5_EXTERNAL),
      },
      {
        id: "exfat",
        kind: "exfat",
        label: "exFAT（ShadowMount）",
        hint: `把游戏目录放到 ${exfatPath}，完成后会尝试重启 ShadowMount`,
        install_path: exfatPath,
        ...probePath(exfatPath),
      },
    ].map((item) => ({
      ...item,
      path: item.install_path,
      selectable: item.present,
    }));
  }

  const downloadPath = pcDownloadDir();
  ensureDir(downloadPath);
  const probe = probePath(downloadPath);
  return [
    {
      id: "downloads",
      kind: "downloads",
      label: "下载目录",
      hint: "PC 调试时文件落到本机下载目录",
      install_path: downloadPath,
      ...probe,
      path: downloadPath,
      selectable: probe.present,
    },
  ];
}

function readPreference(prefFile) {
  try {
    if (!fs.existsSync(prefFile)) return null;
    const data = JSON.parse(fs.readFileSync(prefFile, "utf8"));
    return typeof data?.target_id === "string" ? data.target_id : null;
  } catch {
    return null;
  }
}

function writePreference(prefFile, targetId) {
  fs.mkdirSync(path.dirname(prefFile), { recursive: true });
  const tmp = `${prefFile}.tmp`;
  fs.writeFileSync(tmp, JSON.stringify({ target_id: targetId }, null, 2));
  fs.renameSync(tmp, prefFile);
}

function pickDefault(targets, preferredId) {
  if (preferredId) {
    const preferred = targets.find((item) => item.id === preferredId && item.selectable);
    if (preferred) return preferred.id;
  }
  return targets.find((item) => item.selectable)?.id || null;
}

function getStorage(prefFile) {
  const mode = resolveMode();
  const targets = buildTargets(mode);
  const preferred = readPreference(prefFile);
  const selected_id = pickDefault(targets, preferred);
  return {
    mode,
    mode_label: mode === "ps5" ? "PS5" : "PC",
    selected_id,
    targets,
  };
}

function cloudDownload(gameId, { userAgent, target } = {}) {
  return new Promise((resolve) => {
    let settled = false;
    const finish = (value) => {
      if (settled) return;
      settled = true;
      resolve(value);
    };
    let url;
    try {
      url = new URL(`/api/games/${gameId}/download`, getApiOrigin());
    } catch {
      finish({ ok: false, status: 0, data: { error: "api_unavailable" } });
      return;
    }
    const body = JSON.stringify({
      target_id: target?.id || "",
      install_path: target?.install_path || "",
      kind: target?.kind || "",
    });
    const headers = {
      accept: "application/json",
      "content-type": "application/json",
      "content-length": Buffer.byteLength(body),
      "x-gamefun-gateway": GATEWAY_SECRET,
      "user-agent": userAgent || "GameFun-PS5Client/1.0",
    };
    const transport = url.protocol === "https:" ? https : http;
    const req = transport.request(
      {
        protocol: url.protocol,
        hostname: url.hostname,
        port: url.port,
        path: `${url.pathname}${url.search}`,
        method: "POST",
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
          const status = res.statusCode || 0;
          finish({ ok: status >= 200 && status < 300, status, data });
        });
      },
    );
    req.setTimeout(8000, () => {
      req.destroy();
      finish({ ok: false, status: 0, data: { error: "api_unavailable" } });
    });
    req.on("error", () => {
      finish({ ok: false, status: 0, data: { error: "api_unavailable" } });
    });
    req.write(body);
    req.end();
  });
}

function createStorageRouter({
  prefFile,
  queueFile,
  notesFile,
  favoritesFile,
  enqueueDownload,
  startDownload,
}) {
  const router = express.Router();
  router.use(express.json({ limit: "32kb" }));

  router.get("/storage", (_req, res) => {
    try {
      res.json(getStorage(prefFile));
    } catch (error) {
      console.error("storage probe failed", error);
      res.status(500).json({ error: "storage_probe_failed" });
    }
  });

  router.put("/storage/selection", (req, res) => {
    try {
      const targetId = String(req.body?.target_id || "").trim();
      const storage = getStorage(prefFile);
      const target = storage.targets.find((item) => item.id === targetId);
      if (!target) {
        res.status(400).json({ error: "target_not_found" });
        return;
      }
      if (!target.selectable) {
        res.status(400).json({ error: "target_unavailable" });
        return;
      }
      writePreference(prefFile, target.id);
      res.json({ ...getStorage(prefFile), selected: target });
    } catch (error) {
      console.error("storage selection failed", error);
      res.status(500).json({ error: "storage_probe_failed" });
    }
  });

  router.post("/download", async (req, res) => {
    try {
      const { pushNote, TEMP_SUFFIX } = await import("./local-inbox.js");
      const gameId = Number(req.body?.game_id);
      if (!Number.isInteger(gameId) || gameId <= 0) {
        res.status(400).json({ error: "game_id_required" });
        return;
      }
      const sizeMb = Math.max(Number(req.body?.size_mb) || 0, 0);
      const storage = getStorage(prefFile);
      const requested = String(req.body?.target_id || storage.selected_id || "").trim();
      const target =
        storage.targets.find((item) => item.id === requested) ||
        storage.targets.find((item) => item.id === storage.selected_id) ||
        null;
      if (!target) {
        res.status(400).json({ error: "target_not_found", storage });
        return;
      }
      if (!target.selectable) {
        res.status(400).json({
          error: "target_unavailable",
          storage,
          target,
        });
        return;
      }

      writePreference(prefFile, target.id);
      const needBytes = sizeMb > 0 ? sizeMb * 1024 * 1024 : 0;
      const enough = needBytes <= 0 || target.free_bytes >= needBytes;
      const targetInfo = {
        id: target.id,
        kind: target.kind,
        label: target.label,
        install_path: target.install_path,
        present: target.present,
        total_gb: target.total_gb,
        used_gb: target.used_gb,
        free_gb: target.free_gb,
        used_ratio: target.used_ratio,
      };
      const payload = {
        mode: storage.mode,
        mode_label: storage.mode_label,
        target: targetInfo,
        storage: getStorage(prefFile),
        enough_space: enough,
        need_mb: sizeMb,
        temp_suffix: TEMP_SUFFIX,
        resume: true,
      };

      if (!enough) {
        pushNote(notesFile, {
          type: "capacity",
          title: "安装被拦截：空间不足",
          body: `《${String(req.body?.title || `游戏 #${gameId}`).slice(0, 80)}》需要约 ${(sizeMb / 1024).toFixed(1)} GB，${target.label}仅剩 ${target.free_gb} GB。请先到下载队列页管理并释放空间。`,
          href: "/downloads",
        });
        res.status(409).json({
          error: "not_enough_space",
          message: "空间不足，请先释放空间后再安装",
          ...payload,
        });
        return;
      }

      const cloud = await cloudDownload(gameId, {
        userAgent: req.headers["user-agent"],
        target,
      });
      payload.cloud = cloud.data || {};

      const sourceUrl = String(cloud.data?.source_url || req.body?.source_url || "").trim();
      let status = "queued";
      if (sourceUrl) status = "queued";
      else if (cloud.data?.error === "download_not_configured" || cloud.status === 501) {
        status = "waiting_channel";
      } else if (!cloud.ok && cloud.data?.mode !== "client_fetch") {
        status = "failed";
      }

      const packageFormat = String(
        req.body?.package_format || cloud.data?.package_format || "",
      ).slice(0, 64);
      // 重新安装标记：详情页「重新安装」入口带入（exFAT 重装时用于清除旧目录）
      const wasInstalled = req.body?.was_installed === true;
      const titleIds = Array.isArray(req.body?.title_ids)
        ? req.body.title_ids.map((t) => String(t).slice(0, 32)).filter(Boolean)
        : [];
      const queueItem = enqueueDownload({
        game_id: gameId,
        title: req.body?.title,
        cover_url: req.body?.cover_url,
        size_mb: sizeMb || Number(cloud.data?.size_mb) || 0,
        package_format: packageFormat,
        target_id: target.id,
        target_label: target.label,
        install_path: target.install_path,
        source_url: sourceUrl,
        // NAS 本地源的 HTTP 内容通道（PC 无 SMB 挂载时 worker 回退逐文件 Range 拉取）
        content_base: cloud.data?.content_base || "",
        content_origin: cloud.data?.content_origin || "",
        status,
        resume_supported: true,
        was_installed: wasInstalled,
        title_ids: titleIds,
        error: sourceUrl ? "" : cloud.data?.error || (status === "failed" ? "download_failed" : ""),
      });
      payload.queue_item = queueItem;

      if (sourceUrl && typeof startDownload === "function") {
        startDownload(queueItem.id);
      }

      if (sourceUrl || status === "waiting_channel") {
        res.json({
          started: true,
          waiting_channel: !sourceUrl,
          ...payload,
        });
        return;
      }
      res.status(cloud.status || 502).json({
        error: cloud.data?.error || "download_failed",
        started: false,
        ...payload,
      });
    } catch (error) {
      console.error("client download failed", error);
      res.status(500).json({ error: "download_failed" });
    }
  });

  return router;
}

export { createStorageRouter, getStorage };
