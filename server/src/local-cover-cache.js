/**
 * 本机封面 / 首页末帧缓存（与 PS5 GAMEFUN_ROOT/cache 对齐）。
 * GET /cache/covers/<按地址命名的文件> 命中即返回；缺文件时可按 ?src=/images/... 回源写入。
 */
import express from "express";
import fs from "node:fs";
import http from "node:http";
import https from "node:https";
import path from "node:path";
import { getApiOrigin } from "./runtime-config.js";

const COVER_MAX = 2 * 1024 * 1024;
const GATEWAY_SECRET = process.env.GATEWAY_SECRET ?? "gamefun-local-gateway";

function djb2hex(text) {
  let hash = 5381;
  for (let i = 0; i < text.length; i += 1) {
    hash = ((hash << 5) + hash + text.charCodeAt(i)) >>> 0;
  }
  return hash.toString(16).padStart(8, "0");
}

export function coverCacheName(src) {
  const url = String(src || "").trim();
  if (!url) return "";
  let pathname = url;
  try {
    if (/^https?:\/\//i.test(url)) {
      pathname = new URL(url).pathname || "";
    } else {
      const cut = pathname.search(/[?#]/);
      if (cut >= 0) pathname = pathname.slice(0, cut);
    }
  } catch {
    const cut = pathname.search(/[?#]/);
    if (cut >= 0) pathname = pathname.slice(0, cut);
  }
  pathname = pathname.replace(/^\/+/, "");
  let safe = pathname.replace(/[^A-Za-z0-9._-]+/g, "_").replace(/_+/g, "_");
  safe = safe.replace(/^_+|_+$/g, "");
  const extMatch = safe.match(/\.(jpe?g|png|webp|gif)$/i);
  const ext = extMatch ? extMatch[0] : "";
  if (safe.length > 160) {
    safe = `${safe.slice(0, Math.max(1, 160 - ext.length))}${ext}`;
  }
  if (!safe) safe = ext ? `cover${ext}` : "cover.jpg";
  return `${djb2hex(url)}_${safe}`;
}

function safeCoverFileName(name) {
  const text = String(name || "");
  if (!text || text.includes("..") || text.includes("/") || text.includes("\\")) return "";
  if (!/^[A-Za-z0-9._-]+$/.test(text)) return "";
  return text.slice(0, 200);
}

function imagesPathFromSrc(src) {
  const raw = String(src || "").trim();
  if (!raw) return "";
  if (raw.startsWith("/images/")) return raw;
  try {
    if (/^https?:\/\//i.test(raw)) {
      const parsed = new URL(raw);
      if (parsed.pathname.startsWith("/images/")) {
        return `${parsed.pathname}${parsed.search || ""}`;
      }
    }
  } catch {
    /* ignore */
  }
  return "";
}

function fetchUpstream(srcPath) {
  return new Promise((resolve, reject) => {
    const target = new URL(srcPath, getApiOrigin());
    const transport = target.protocol === "https:" ? https : http;
    const req = transport.request(
      {
        protocol: target.protocol,
        hostname: target.hostname,
        port: target.port,
        path: `${target.pathname}${target.search}`,
        method: "GET",
        headers: {
          "x-gamefun-gateway": GATEWAY_SECRET,
          "user-agent": "Mozilla/5.0 (PlayStation; PlayStation 5) AppleWebKit/605.1.15",
          accept: "*/*",
        },
      },
      (res) => {
        if ((res.statusCode || 500) >= 300) {
          res.resume();
          reject(new Error(`upstream_${res.statusCode}`));
          return;
        }
        const chunks = [];
        let total = 0;
        res.on("data", (chunk) => {
          total += chunk.length;
          if (total > COVER_MAX) {
            req.destroy();
            reject(new Error("too_large"));
            return;
          }
          chunks.push(chunk);
        });
        res.on("end", () => resolve(Buffer.concat(chunks)));
        res.on("error", reject);
      },
    );
    req.on("error", reject);
    req.end();
  });
}

function mimeFor(filePath) {
  const ext = path.extname(filePath).toLowerCase();
  if (ext === ".png") return "image/png";
  if (ext === ".webp") return "image/webp";
  if (ext === ".gif") return "image/gif";
  if (ext === ".svg") return "image/svg+xml";
  return "image/jpeg";
}

export function createCoverCache({ dataDir }) {
  const cacheDir = path.join(dataDir, "cache");
  const coverDir = path.join(cacheDir, "covers");
  const listFile = path.join(cacheDir, "home-list.json");
  fs.mkdirSync(coverDir, { recursive: true });

  const api = express.Router();
  api.use(express.json({ limit: "512kb" }));

  api.get("/cache/home-list", (_req, res) => {
    try {
      if (!fs.existsSync(listFile)) {
        res.json({ games: [] });
        return;
      }
      const data = JSON.parse(fs.readFileSync(listFile, "utf8"));
      res.json(data && typeof data === "object" ? data : { games: [] });
    } catch {
      res.json({ games: [] });
    }
  });

  api.put("/cache/home-list", (req, res) => {
    const body = req.body && typeof req.body === "object" ? req.body : {};
    const games = Array.isArray(body.games) ? body.games : [];
    fs.mkdirSync(cacheDir, { recursive: true });
    fs.writeFileSync(listFile, JSON.stringify({ ...body, games }));
    res.json({ ok: true, count: games.length });
  });

  api.put("/cache/cover", async (req, res) => {
    const src = String(req.body?.url || "").trim();
    const imagesPath = imagesPathFromSrc(src);
    if (!imagesPath) {
      res.status(400).json({ error: "url_invalid" });
      return;
    }
    const name = coverCacheName(src);
    try {
      const buf = await fetchUpstream(imagesPath);
      fs.writeFileSync(path.join(coverDir, name), buf);
      res.json({ ok: true, name });
    } catch {
      res.status(502).json({ error: "cover_fetch_failed" });
    }
  });

  const files = express.Router();
  files.get("/covers/:name", async (req, res) => {
    const name = safeCoverFileName(req.params.name);
    if (!name) {
      res.status(400).end();
      return;
    }
    const file = path.join(coverDir, name);
    const refresh = String(req.query.refresh || "") === "1";
    const src = imagesPathFromSrc(String(req.query.src || ""));
    try {
      if (!refresh && fs.existsSync(file)) {
        res.setHeader("Cache-Control", "public, max-age=31536000");
        res.type(mimeFor(file));
        res.sendFile(file);
        return;
      }
      if (!src) {
        res.status(404).end();
        return;
      }
      const buf = await fetchUpstream(src);
      fs.writeFileSync(file, buf);
      res.setHeader("Cache-Control", "public, max-age=31536000");
      res.type(mimeFor(file));
      res.send(buf);
    } catch {
      if (fs.existsSync(file)) {
        res.setHeader("Cache-Control", "public, max-age=31536000");
        res.type(mimeFor(file));
        res.sendFile(file);
        return;
      }
      res.status(404).end();
    }
  });

  return { api, files };
}
