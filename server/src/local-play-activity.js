/**
 * 本机存档扫描 → 上报后端；商店「公开游玩记录」开关。
 */
import express from "express";
import fs from "node:fs";
import http from "node:http";
import https from "node:https";
import path from "node:path";
import { getApiOrigin, getDeviceHeaders } from "./runtime-config.js";
import { scanSaveTitles } from "./save-scan.js";

const GATEWAY_SECRET = process.env.GATEWAY_SECRET ?? "gamefun-local-gateway";

function emptyState() {
  return { activeLicenseId: null, users: {} };
}

function readState(dataFile) {
  if (!fs.existsSync(dataFile)) return emptyState();
  try {
    const data = JSON.parse(fs.readFileSync(dataFile, "utf8"));
    if (!data || typeof data !== "object") return emptyState();
    if (!data.users || typeof data.users !== "object") data.users = {};
    return data;
  } catch {
    return emptyState();
  }
}

function writeState(dataFile, state) {
  fs.mkdirSync(path.dirname(dataFile), { recursive: true });
  const tmp = `${dataFile}.tmp`;
  fs.writeFileSync(tmp, JSON.stringify(state, null, 2));
  fs.renameSync(tmp, dataFile);
}

function activeUser(state) {
  if (!state.activeLicenseId) return null;
  return state.users[String(state.activeLicenseId)] || null;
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
      ...getDeviceHeaders(),
    };
    if (token) headers["x-gamefun-license"] = token;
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
          const status = res.statusCode || 0;
          finish({ ok: status >= 200 && status < 300, status, data });
        });
      },
    );
    req.setTimeout(12000, () => {
      req.destroy();
      finish({ ok: false, status: 0, data: { error: "api_unavailable" } });
    });
    req.on("error", () => {
      finish({ ok: false, status: 0, data: { error: "api_unavailable" } });
    });
    if (payload) req.write(payload);
    req.end();
  });
}

export function createPlayActivityRouter(favoritesFile) {
  const router = express.Router();
  router.use(express.json({ limit: "256kb" }));

  router.get("/play-activity", async (req, res) => {
    const state = readState(favoritesFile);
    const user = activeUser(state);
    if (!user?.token) {
      res.status(403).json({ error: "license_missing" });
      return;
    }
    const scan = scanSaveTitles();
    const remote = await cloud("GET", "/api/play-activity", {
      token: user.token,
      userAgent: req.headers["user-agent"],
    });
    // 本机开关优先；cloud 字段放前面，避免 remote.share 覆盖本地态。
    // 云端失败仍返回 200，避免前端把开关当成加载失败一直显示关。
    const share = Boolean(user.sharePlayActivity ?? remote.data?.share);
    res.status(200).json({
      ...(remote.ok ? remote.data : { cloud_error: remote.data?.error || "api_unavailable" }),
      share,
      local_titles: scan.titles,
      roots_scanned: scan.roots_scanned,
    });
  });

  router.put("/play-activity", async (req, res) => {
    const state = readState(favoritesFile);
    const user = activeUser(state);
    if (!user?.token) {
      res.status(403).json({ error: "license_missing" });
      return;
    }
    const share =
      typeof req.body?.share === "boolean" ? req.body.share : undefined;
    const doScan = req.body?.scan !== false;
    const scan = doScan ? scanSaveTitles() : { titles: [], roots_scanned: [] };
    const titles =
      Array.isArray(req.body?.titles) && req.body.titles.length
        ? req.body.titles
        : scan.titles;

    const body = {};
    if (share !== undefined) body.share = share;
    if (doScan || Array.isArray(req.body?.titles)) body.titles = titles;

    const remote = await cloud("PUT", "/api/play-activity", {
      token: user.token,
      body,
      userAgent: req.headers["user-agent"],
    });
    if (remote.ok && share !== undefined) {
      user.sharePlayActivity = share;
      writeState(favoritesFile, state);
    }
    if (!remote.ok) {
      res.status(remote.status || 502).json(remote.data || { error: "sync_failed" });
      return;
    }
    res.json({
      ...remote.data,
      local_titles: scan.titles,
      roots_scanned: scan.roots_scanned,
      share: share !== undefined ? share : Boolean(remote.data?.share),
    });
  });

  router.post("/play-activity/scan", async (req, res) => {
    const state = readState(favoritesFile);
    const user = activeUser(state);
    if (!user?.token) {
      res.status(403).json({ error: "license_missing" });
      return;
    }
    const scan = scanSaveTitles();
    const share = Boolean(user.sharePlayActivity);
    if (!share) {
      res.json({
        share: false,
        uploaded: false,
        ...scan,
        message: "未开启公开游玩记录，仅完成本机扫描",
      });
      return;
    }
    const remote = await cloud("PUT", "/api/play-activity", {
      token: user.token,
      body: { share: true, titles: scan.titles },
      userAgent: req.headers["user-agent"],
    });
    if (!remote.ok) {
      res.status(remote.status || 502).json({
        ...scan,
        share: true,
        uploaded: false,
        error: remote.data?.error || "sync_failed",
      });
      return;
    }
    res.json({
      share: true,
      uploaded: true,
      ...scan,
      matched_count: remote.data?.matched_count,
      title_count: remote.data?.title_count,
    });
  });

  return router;
}
