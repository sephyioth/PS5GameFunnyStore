/**
 * PS5 本机「已安装游戏」：
 * 1) 优先读 ShadowMountPlus HTTP API：POST http://127.0.0.1:10101/api/v1/games
 * 2) 失败时回退扫描 exFAT 目录名 / mock
 * 与 games.product_code（如 PPSA13195/PPSA13197）匹配即视为已安装 → 详情页显示「重新安装」。
 */
import express from "express";
import fs from "node:fs";
import http from "node:http";
import https from "node:https";
import path from "node:path";

const PS5_EXFAT = () =>
  String(process.env.PS5_EXFAT_DIR || "").trim() || "/mnt/usb0/exFAT";
const PS5_APP_EXTRA_DIRS = () =>
  String(process.env.PS5_INSTALLED_SCAN_DIRS || "").trim();

/** ShadowMountPlus 默认本机 API（真机边车 / PS5 本机） */
const SHADOWMOUNT_ORIGIN = () =>
  String(process.env.SHADOWMOUNT_API_ORIGIN || process.env.PS5_SHADOWMOUNT_API || "")
    .trim()
    .replace(/\/+$/, "") || "http://127.0.0.1:10101";

/** Title ID 形如 PPSA12345 / CUSA12345 */
const TITLE_ID_RE = /\b(PPSA|CUSA|NPWR)[0-9]{4,6}(?:-[a-z])?\b/gi;

function extractTitleIds(name) {
  const text = String(name || "");
  if (!text) return [];
  const out = new Set();
  let m;
  const re = new RegExp(TITLE_ID_RE.source, "gi");
  while ((m = re.exec(text)) !== null) {
    const raw = m[0].toUpperCase();
    const main = raw.replace(/-[A-Z]$/, "");
    out.add(main);
  }
  return [...out];
}

function scanDirTitleIds(dir) {
  const found = new Set();
  let entries;
  try {
    entries = fs.readdirSync(dir, { withFileTypes: true });
  } catch {
    return [];
  }
  for (const ent of entries) {
    if (!ent.name || ent.name.startsWith(".")) continue;
    for (const id of extractTitleIds(ent.name)) found.add(id);
  }
  return [...found];
}

function scanDirFallback() {
  const sources = [
    { id: "exfat", dir: PS5_EXFAT() },
    ...(PS5_APP_EXTRA_DIRS()
      .split(":")
      .map((d) => d.trim())
      .filter(Boolean)
      .map((d) => ({ id: "extra", dir: d }))),
    { id: "mock", dir: path.resolve("data/mock-installed") },
  ];
  const bySource = {};
  const all = new Set();
  for (const src of sources) {
    const ids = scanDirTitleIds(src.dir);
    if (ids.length) {
      bySource[src.id] = { dir: src.dir, titles: ids };
      ids.forEach((id) => all.add(id));
    }
  }
  return { title_ids: [...all], sources: bySource, via: "dir_scan" };
}

/**
 * POST ShadowMountPlus /api/v1/games → 提取 title_id 列表。
 * 库里出现的 Title（folder / image / installed PKG）都视为「已安装/可玩」。
 */
function fetchShadowMountGames(origin = SHADOWMOUNT_ORIGIN(), timeoutMs = 8000) {
  return new Promise((resolve, reject) => {
    let url;
    try {
      url = new URL(`${origin}/api/v1/games`);
    } catch (err) {
      reject(err);
      return;
    }
    const lib = url.protocol === "https:" ? https : http;
    const body = JSON.stringify({ include_size: false });
    const req = lib.request(
      {
        protocol: url.protocol,
        hostname: url.hostname,
        port: url.port || (url.protocol === "https:" ? 443 : 80),
        path: url.pathname,
        method: "POST",
        headers: {
          "content-type": "application/json",
          "content-length": Buffer.byteLength(body),
          accept: "application/json",
          connection: "close",
        },
        timeout: timeoutMs,
      },
      (res) => {
        const chunks = [];
        res.on("data", (c) => chunks.push(c));
        res.on("end", () => {
          const raw = Buffer.concat(chunks).toString("utf8");
          if ((res.statusCode || 0) >= 400) {
            reject(new Error(`shadowmount_http_${res.statusCode}`));
            return;
          }
          try {
            resolve(JSON.parse(raw));
          } catch (err) {
            reject(err);
          }
        });
      },
    );
    req.on("timeout", () => {
      req.destroy();
      reject(new Error("shadowmount_timeout"));
    });
    req.on("error", reject);
    req.write(body);
    req.end();
  });
}

function titleIdsFromShadowMountPayload(payload) {
  const games = Array.isArray(payload?.games) ? payload.games : [];
  const all = new Set();
  for (const g of games) {
    const id = String(g?.title_id || "")
      .trim()
      .toUpperCase()
      .replace(/-[A-Z]$/, "");
    if (id && /^(PPSA|CUSA|NPWR)[0-9]{4,6}$/.test(id)) all.add(id);
  }
  // 兜底：整段 JSON 里扫 title_id 字段（字段顺序/嵌套变化时）
  if (!all.size && payload) {
    const blob = typeof payload === "string" ? payload : JSON.stringify(payload);
    for (const id of extractTitleIds(blob.replace(/"title_id"\s*:\s*"/gi, " "))) {
      all.add(id);
    }
  }
  return [...all];
}

async function scanInstalledTitleIds() {
  try {
    const origin = SHADOWMOUNT_ORIGIN();
    const payload = await fetchShadowMountGames(origin);
    const title_ids = titleIdsFromShadowMountPayload(payload);
    return {
      title_ids,
      sources: {
        shadowmount: {
          origin,
          count: title_ids.length,
          api_status: payload?.status ?? 0,
        },
      },
      via: "shadowmount",
    };
  } catch (err) {
    const fallback = scanDirFallback();
    fallback.shadowmount_error = String(err?.message || err);
    return fallback;
  }
}

function titleIdsFromProductCode(productCode) {
  const text = String(productCode || "");
  if (!text) return [];
  return extractTitleIds(text.replace(/[/\\,，\s]+/g, " "));
}

function createInstalledRouter({ favoritesFile }) {
  const router = express.Router();
  router.use(express.json({ limit: "32kb" }));

  const stateFile = path.join(path.dirname(favoritesFile), "installed-scan.json");
  let lastScan = { at: 0, result: null };
  let inflight = null;

  async function scan({ force = false } = {}) {
    const now = Date.now();
    if (!force && lastScan.result && now - lastScan.at < 60000) {
      return lastScan.result;
    }
    if (inflight) return inflight;
    inflight = (async () => {
      const result = await scanInstalledTitleIds();
      result.scanned_at = new Date().toISOString();
      lastScan = { at: Date.now(), result };
      try {
        fs.mkdirSync(path.dirname(stateFile), { recursive: true });
        fs.writeFileSync(stateFile, JSON.stringify(result, null, 2));
      } catch {
        /* 尽力持久化 */
      }
      return result;
    })();
    try {
      return await inflight;
    } finally {
      inflight = null;
    }
  }

  router.get("/installed", async (req, res) => {
    try {
      const force = String(req.query?.force || "") === "1";
      const result = await scan({ force });
      res.json({
        ...result,
        cached: !force && Date.now() - lastScan.at < 60000,
      });
    } catch (error) {
      console.error("installed scan failed", error);
      res.status(500).json({ error: "installed_scan_failed" });
    }
  });

  router.post("/installed/check", async (req, res) => {
    try {
      const codes = req.body?.product_codes || {};
      const result = await scan({});
      const installed = new Set(result.title_ids || []);
      const out = {};
      for (const [gameId, code] of Object.entries(codes)) {
        const ids = titleIdsFromProductCode(code);
        out[gameId] = ids.length > 0 && ids.some((id) => installed.has(id));
      }
      res.json({
        installed: out,
        title_ids: result.title_ids,
        via: result.via || null,
      });
    } catch (error) {
      console.error("installed check failed", error);
      res.status(500).json({ error: "installed_check_failed" });
    }
  });

  return router;
}

export {
  createInstalledRouter,
  scanInstalledTitleIds,
  extractTitleIds,
  titleIdsFromProductCode,
  fetchShadowMountGames,
};
