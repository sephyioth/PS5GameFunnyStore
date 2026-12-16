/**
 * 本机大文件下载：HTTP Range 断点续传，临时文件统一 .gamefun。
 * 适合 100GB+：边下边写、可中断后续传，完成后去掉 .gamefun 后缀。
 */
import fs from "node:fs";
import http from "node:http";
import https from "node:https";
import path from "node:path";
import { URL } from "node:url";
import {
  finalizePs5Install,
  isExfat,
  normalizeFormat,
  exfatDir,
  isPcRuntime,
  isImageContainerName,
  detectContentLayoutFromFiles,
  promoteImagesToDiskRoot,
} from "./ps5-install.js";
import { getApiOrigin, getDeviceHeaders } from "./runtime-config.js";

const GATEWAY_SECRET = process.env.GATEWAY_SECRET ?? "gamefun-local-gateway";
const TEMP_SUFFIX = ".gamefun";
const PROGRESS_EVERY_BYTES = 2 * 1024 * 1024; // 每约 2MB 或 1s 回写一次进度
const PROGRESS_EVERY_MS = 1000;
/** 跨网多通道：单 TCP 常被运营商/路径卡在几十 Mbps；多 Range 并行打满上行 */
const CONTENT_PARALLEL = Math.max(1, Math.min(16, Number(process.env.CONTENT_PARALLEL || 8)));
const CONTENT_PARALLEL_MIN_BYTES = Math.max(
  8 * 1024 * 1024,
  Number(process.env.CONTENT_PARALLEL_MIN_BYTES || 32 * 1024 * 1024),
);

const running = new Map();
/** @type {Map<string, { t: number, bytes: number, ema: number }>} */
const speedState = new Map();

function transportFor(url) {
  return url.protocol === "https:" ? https : http;
}

function requestOnce(url, { method = "GET", headers = {}, timeout = 30000 } = {}) {
  return new Promise((resolve, reject) => {
    const target = typeof url === "string" ? new URL(url) : url;
    let settled = false;
    const req = transportFor(target).request(
      {
        protocol: target.protocol,
        hostname: target.hostname,
        port: target.port,
        path: `${target.pathname}${target.search}`,
        method,
        headers,
      },
      (res) => {
        settled = true;
        // 响应头已到：撤销请求阶段超时。数据阶段的停滞由调用方 watchdog 负责，
        // 否则长下载会在 timeout 毫秒后被 socket 空闲超时误杀。
        req.setTimeout(0);
        resolve({ req, res, url: target });
      },
    );
    req.setTimeout(timeout, () => {
      if (settled) return;
      req.destroy(new Error("timeout"));
    });
    req.on("error", (err) => {
      if (!settled) reject(err);
    });
    req.end();
  });
}

function sanitizeName(name) {
  const text = String(name || "game")
    .replace(/[<>:"/\\|?*\x00-\x1f]/g, "_")
    .replace(/\s+/g, " ")
    .trim()
    .slice(0, 80);
  return text || "game";
}

function isLocalSource(sourceUrl) {
  const text = String(sourceUrl || "").trim();
  if (!text) return false;
  if (/^https?:\/\//i.test(text)) return false;
  if (text.startsWith("file://")) return true;
  if (text.startsWith("/")) return true;
  if (/^[A-Za-z]:[\\/]/.test(text)) return true;
  return false;
}

function localSourcePath(sourceUrl) {
  const text = String(sourceUrl || "").trim();
  let raw = text;
  if (text.startsWith("file://")) {
    try {
      raw = decodeURIComponent(text.replace(/^file:\/\//, ""));
    } catch {
      raw = text.replace(/^file:\/\//, "");
    }
  }
  return smbMountFallback(raw);
}

/**
 * 群晖绝对路径 /volume1/... → 本机 SMB 挂载 /Volumes/...
 * 原路径存在（群晖本机运行）则原样返回；用于 PS5 边车在开发机/中继上直读 NAS 文件。
 */
const SMB_PREFIX = "/volume1/";
function smbMountFallback(p) {
  if (!p || !p.startsWith(SMB_PREFIX)) return p;
  try {
    if (fs.existsSync(p)) return p;
  } catch {
    return p;
  }
  const text = p.replace(/\\/g, "/");
  const marker = "/共享文件夹/";
  const idx = text.indexOf(marker);
  if (idx >= 0) {
    const tail = text.slice(idx + marker.length);
    for (const prefix of ["/Volumes/共享文件夹", "/Volumes/Shared Folder"]) {
      const candidate = tail ? `${prefix}/${tail}` : prefix;
      try {
        if (fs.existsSync(candidate)) return candidate;
      } catch {
        /* keep trying */
      }
    }
  }
  const rest = text.slice(SMB_PREFIX.length);
  const [share, ...rem] = rest.split("/");
  if (share) {
    const candidate = rem.length ? `/Volumes/${share}/${rem.join("/")}` : `/Volumes/${share}`;
    try {
      if (fs.existsSync(candidate)) return candidate;
    } catch {
      /* ignore */
    }
  }
  return p;
}

function guessFilename(sourceUrl, title) {
  try {
    if (isLocalSource(sourceUrl)) {
      const resolved = resolveLocalSourceFile(localSourcePath(sourceUrl));
      if (resolved) {
        const base = path.basename(resolved);
        if (base && base.includes(".")) return sanitizeName(base);
      }
    }
    const u = new URL(sourceUrl);
    const base = path.basename(u.pathname || "");
    if (base && base !== "/" && base.includes(".")) return sanitizeName(decodeURIComponent(base));
  } catch {
    /* ignore */
  }
  return `${sanitizeName(title)}.bin`;
}

function buildPaths(installPath, sourceUrl, title) {
  const dir = installPath || process.cwd();
  const finalName = guessFilename(sourceUrl, title);
  const finalPath = path.join(dir, finalName);
  const tempPath = `${finalPath}${TEMP_SUFFIX}`;
  return { finalPath, tempPath, finalName };
}

/** 禁止误删盘符 / 挂载根 */
function isProtectedCleanupPath(raw) {
  const norm = path
    .resolve(String(raw || ""))
    .replace(/\\/g, "/")
    .replace(/\/+$/, "");
  if (!norm || norm === "/" || norm.length < 8) return true;
  const blocked = new Set([
    "/mnt",
    "/mnt/ext1",
    "/mnt/usb0",
    "/mnt/usb0/exFAT",
    "/data",
    "/home",
    "/usr",
    "/var",
    "/tmp",
  ]);
  if (blocked.has(norm)) return true;
  const base = path.basename(norm);
  if (["ext1", "usb0", "exFAT", "mnt", "data", "home", "usr", "var", "tmp"].includes(base)) {
    return true;
  }
  return false;
}

function tryRemovePath(raw, cleaned) {
  const p = String(raw || "").trim();
  if (!p || isProtectedCleanupPath(p)) return;
  try {
    if (!fs.existsSync(p)) return;
    fs.rmSync(p, { recursive: true, force: true });
    cleaned.push(p);
  } catch {
    /* ignore */
  }
}

function looksLikeGameFolder(raw) {
  if (isProtectedCleanupPath(raw)) return false;
  const base = path.basename(String(raw || ""));
  if (!base) return false;
  if (/^(PPSA|CUSA|PPKG)/i.test(base) || /^game-/i.test(base)) return true;
  if (/^[PC][A-Z0-9]+-/i.test(base) && base.length >= 6) return true;
  return false;
}

/**
 * 取消下载后清理半成品：.gamefun 临时文件，以及未完成写入的 final_path 目录/文件。
 * 已完成（status=done）不删 final，只清残留 .gamefun。
 */
function cleanupDownloadArtifacts(item) {
  const cleaned = [];
  if (!item || typeof item !== "object") return cleaned;
  const tempPath = String(item.temp_path || "").trim();
  const finalPath = String(item.final_path || "").trim();
  if (tempPath.endsWith(TEMP_SUFFIX)) {
    tryRemovePath(tempPath, cleaned);
    if (item.status !== "done") {
      tryRemovePath(tempPath.slice(0, -TEMP_SUFFIX.length), cleaned);
    }
  }
  if (finalPath && !finalPath.endsWith(TEMP_SUFFIX)) {
    tryRemovePath(`${finalPath}${TEMP_SUFFIX}`, cleaned);
  }
  if (finalPath && item.status !== "done") {
    tryRemovePath(finalPath, cleaned);
    const parent = path.dirname(finalPath);
    if (looksLikeGameFolder(parent)) tryRemovePath(parent, cleaned);
  }
  return cleaned;
}

async function headInfo(sourceUrl) {
  try {
    const { res } = await requestOnce(sourceUrl, {
      method: "HEAD",
      headers: { "user-agent": "GameFun-PS5Client/1.0" },
      timeout: 20000,
    });
    const accept = String(res.headers["accept-ranges"] || "").toLowerCase();
    const length = Number(res.headers["content-length"] || 0);
    const etag = String(res.headers.etag || "").replace(/^W\//, "").trim();
    // drain
    res.resume();
    return {
      resumeSupported: accept.includes("bytes"),
      bytesTotal: Number.isFinite(length) ? length : 0,
      etag,
      status: res.statusCode || 0,
    };
  } catch {
    return { resumeSupported: false, bytesTotal: 0, etag: "", status: 0 };
  }
}

function readActiveToken(favoritesFile) {
  try {
    if (!fs.existsSync(favoritesFile)) return "";
    const data = JSON.parse(fs.readFileSync(favoritesFile, "utf8"));
    const id = data?.activeLicenseId;
    const user = id != null ? data?.users?.[String(id)] : null;
    return String(user?.token || "").trim();
  } catch {
    return "";
  }
}

function cloudPatch(jobCloudId, body, token) {
  if (!jobCloudId || !token) return Promise.resolve();
  return new Promise((resolve) => {
    let target;
    try {
      target = new URL(`/api/downloads/${jobCloudId}`, getApiOrigin());
    } catch {
      resolve();
      return;
    }
    const payload = JSON.stringify(body);
    const headers = {
      accept: "application/json",
      "content-type": "application/json",
      "content-length": Buffer.byteLength(payload),
      "x-gamefun-gateway": GATEWAY_SECRET,
      "x-gamefun-license": token,
      ...getDeviceHeaders(),
      "user-agent": "GameFun-PS5Client/1.0",
    };
    const req = transportFor(target).request(
      {
        protocol: target.protocol,
        hostname: target.hostname,
        port: target.port,
        path: `${target.pathname}${target.search}`,
        method: "PATCH",
        headers,
      },
      (res) => {
        res.resume();
        resolve();
      },
    );
    req.setTimeout(8000, () => {
      req.destroy();
      resolve();
    });
    req.on("error", () => resolve());
    req.write(payload);
    req.end();
  });
}

function cloudCreate(body, token) {
  if (!token) return Promise.resolve(null);
  return new Promise((resolve) => {
    let target;
    try {
      target = new URL("/api/downloads", getApiOrigin());
    } catch {
      resolve(null);
      return;
    }
    const payload = JSON.stringify(body);
    const headers = {
      accept: "application/json",
      "content-type": "application/json",
      "content-length": Buffer.byteLength(payload),
      "x-gamefun-gateway": GATEWAY_SECRET,
      "x-gamefun-license": token,
      ...getDeviceHeaders(),
      "user-agent": "GameFun-PS5Client/1.0",
    };
    const req = transportFor(target).request(
      {
        protocol: target.protocol,
        hostname: target.hostname,
        port: target.port,
        path: `${target.pathname}${target.search}`,
        method: "POST",
        headers,
      },
      (res) => {
        const chunks = [];
        res.on("data", (c) => chunks.push(c));
        res.on("end", () => {
          try {
            const data = JSON.parse(Buffer.concat(chunks).toString("utf8") || "{}");
            resolve(data.job || null);
          } catch {
            resolve(null);
          }
        });
      },
    );
    req.setTimeout(8000, () => {
      req.destroy();
      resolve(null);
    });
    req.on("error", () => resolve(null));
    req.write(payload);
    req.end();
  });
}

function progressOf(done, total) {
  if (!total || total <= 0) return 0;
  return Math.min(100, Math.max(0, Math.round((done / total) * 1000) / 10));
}

function clearSpeed(id) {
  speedState.delete(String(id || ""));
}

/** 根据字节增量估算速度（EMA）与 ETA，写入队列字段供前端展示 */
function speedPatch(id, bytesDone, bytesTotal, patch = {}) {
  const key = String(id || "");
  const now = Date.now();
  const done = Math.max(0, Number(bytesDone) || 0);
  const total = Math.max(0, Number(bytesTotal) || 0);
  const prev = speedState.get(key);
  let speedBps = 0;
  if (prev && now > prev.t && done >= prev.bytes) {
    const inst = ((done - prev.bytes) * 1000) / (now - prev.t);
    speedBps = prev.ema > 0 ? prev.ema * 0.65 + inst * 0.35 : inst;
  } else if (prev?.ema) {
    speedBps = prev.ema;
  }
  speedState.set(key, { t: now, bytes: done, ema: Math.max(0, speedBps) });
  const remaining = total > done ? total - done : 0;
  let eta = null;
  if (speedBps >= 1024 && remaining > 0) {
    eta = Math.max(1, Math.ceil(remaining / speedBps));
  }
  return {
    ...patch,
    bytes_done: done,
    bytes_total: total,
    progress: progressOf(done, total),
    speed_bps: Math.round(speedBps),
    eta_seconds: eta,
  };
}

function shouldReportProgress(written, lastReportBytes, lastReportAt) {
  const now = Date.now();
  return (
    written - lastReportBytes >= PROGRESS_EVERY_BYTES ||
    now - lastReportAt >= PROGRESS_EVERY_MS
  );
}

const STALL_TIMEOUT_MS = 45000;

/** 把 [start, endInclusive] 切成 n 段（尽量均匀） */
function splitByteRanges(start, endInclusive, n) {
  const total = endInclusive - start + 1;
  const parts = Math.max(1, Math.min(n, total));
  const out = [];
  let cursor = start;
  for (let i = 0; i < parts; i++) {
    const remainParts = parts - i;
    const remainBytes = endInclusive - cursor + 1;
    const len = Math.floor(remainBytes / remainParts);
    const from = cursor;
    const to = cursor + len - 1;
    out.push({ id: i, start: from, end: to });
    cursor = to + 1;
  }
  return out;
}

/**
 * 多连接 Range 并行写入同一文件（各路 r+ 定点写 / 预分配）。
 * 暂停时截断到「从 baseOffset 起连续已完成」前缀，保证下次可续传。
 */
async function downloadFileMultiRange(url, target, {
  baseOffset = 0,
  fileSize,
  headers,
  parallel = CONTENT_PARALLEL,
  hooks = null,
  onChunk = null,
}) {
  if (!fileSize || fileSize <= baseOffset) {
    throw new Error("multi_range_bad_size");
  }
  {
    const fh = await fs.promises.open(target, fs.existsSync(target) ? "r+" : "w+");
    try {
      const st = await fh.stat();
      if (st.size < fileSize) await fh.truncate(fileSize);
    } finally {
      await fh.close();
    }
  }

  const ranges = splitByteRanges(baseOffset, fileSize - 1, parallel);
  const completed = new Set();
  const controllers = [];
  let aborted = false;
  let firstError = null;

  const destroyAll = () => {
    aborted = true;
    for (const c of controllers) {
      try {
        c.destroy?.();
      } catch {
        /* ignore */
      }
    }
  };
  hooks?.attachDestroy?.(destroyAll);

  const contiguousEnd = () => {
    let pos = baseOffset;
    for (const part of ranges) {
      if (!completed.has(part.id)) break;
      if (part.start !== pos) break;
      pos = part.end + 1;
    }
    return pos;
  };

  await Promise.all(
    ranges.map(async (part) => {
      if (aborted || hooks?.isPaused?.()) {
        destroyAll();
        return;
      }
      const need = part.end - part.start + 1;
      const partHeaders = {
        ...headers,
        range: `bytes=${part.start}-${part.end}`,
      };
      let res;
      try {
        ({ res } = await requestOnce(url, { headers: partHeaders, timeout: 60000 }));
      } catch (err) {
        firstError = firstError || err;
        destroyAll();
        return;
      }
      const code = res.statusCode || 0;
      if (!(code === 200 || code === 206)) {
        res.resume();
        firstError = firstError || new Error(`content_file_http_${code}`);
        destroyAll();
        return;
      }
      const stream = fs.createWriteStream(target, { flags: "r+", start: part.start });
      let got = 0;
      const ctl = {
        destroy: () => {
          try {
            res.destroy();
          } catch {
            /* ignore */
          }
          try {
            stream.destroy();
          } catch {
            /* ignore */
          }
        },
      };
      controllers.push(ctl);
      try {
        await pumpStreamToFile(res, stream, {
          hooks: {
            isPaused: () => aborted || hooks?.isPaused?.(),
            attachDestroy: (fn) => {
              ctl.destroy = () => {
                try {
                  fn?.();
                } catch {
                  /* ignore */
                }
              };
            },
          },
          onChunk: (len) => {
            got += len;
            onChunk?.(len);
            if (got >= need) {
              try {
                res.destroy();
              } catch {
                /* ignore */
              }
            }
          },
        });
        if (!aborted && !hooks?.isPaused?.() && got >= need) completed.add(part.id);
      } catch (err) {
        if (!hooks?.isPaused?.() && !aborted) firstError = firstError || err;
        destroyAll();
      }
    }),
  );

  const doneAt = contiguousEnd();
  try {
    if (doneAt < fileSize) {
      const fh = await fs.promises.open(target, "r+");
      try {
        await fh.truncate(doneAt);
      } finally {
        await fh.close();
      }
    }
  } catch {
    /* ignore */
  }

  if (hooks?.isPaused?.() || aborted) {
    return { written: doneAt, paused: true };
  }
  if (doneAt < fileSize) {
    if (firstError) throw firstError;
    return { written: doneAt, paused: true };
  }
  return { written: fileSize, paused: false };
}

/**
 * 把 HTTP 响应流写入文件的统一泵：
 * - 手动 data→write（带背压），不用 pipe：销毁时 pipe 的 finish/end 事件不可靠，
 *   曾导致暂停/停滞时 Promise 永不落定、下载槽位被永久占住。
 * - 终结判定统一走 res close / stream close / stream error / stream finish，
 *   任何一条路径都保证落定。
 * - 45s 无字节增量 → 判停滞销毁流；调用方按「写入量 < 总量」保留断点置 paused。
 * @returns {Promise<{ stalled: boolean }>}
 */
function pumpStreamToFile(res, stream, { hooks = null, onChunk = null, stallMs = STALL_TIMEOUT_MS } = {}) {
  return new Promise((resolve, reject) => {
    let settled = false;
    let stalled = false;
    let watchdog = null;

    const destroyBoth = () => {
      try {
        res.destroy();
      } catch {
        /* ignore */
      }
      try {
        stream.destroy();
      } catch {
        /* ignore */
      }
    };
    const settle = (err = null) => {
      if (settled) return;
      settled = true;
      if (watchdog) clearTimeout(watchdog);
      res.removeListener("data", onData);
      if (err) reject(err);
      else resolve({ stalled });
    };
    const arm = () => {
      if (watchdog) clearTimeout(watchdog);
      watchdog = setTimeout(() => {
        if (settled) return;
        stalled = true;
        destroyBoth();
      }, stallMs);
    };
    const onData = (chunk) => {
      if (settled) return;
      if (hooks?.isPaused?.()) {
        destroyBoth();
        return; // close 事件负责落定
      }
      arm();
      try {
        onChunk?.(chunk.length);
      } catch {
        /* 进度回调异常不阻断下载 */
      }
      try {
        const ok = stream.write(chunk);
        if (!ok) {
          res.pause();
          stream.once("drain", () => {
            if (!settled) res.resume();
          });
        }
      } catch (err) {
        settle(hooks?.isPaused?.() || stalled ? null : err);
      }
    };

    hooks?.attachDestroy?.(destroyBoth);
    arm();
    res.on("data", onData);
    res.on("end", () => {
      // 数据读完：收尾写入；finish/close 负责落定
      try {
        stream.end();
      } catch {
        settle();
      }
    });
    res.on("error", (err) => {
      if (hooks?.isPaused?.() || stalled) settle();
      else settle(err);
    });
    res.on("close", () => settle());
    stream.on("error", (err) => {
      if (hooks?.isPaused?.() || stalled) settle();
      else settle(err);
    });
    stream.on("finish", () => settle());
    stream.on("close", () => settle());
  });
}

/** 目录形态资源：定位内部唯一大文件（如 PPSA13197-e/PPSA13197-e.exfat） */
function resolveLocalSourceFile(src) {
  try {
    const stat = fs.statSync(src);
    if (stat.isFile()) return src;
    if (!stat.isDirectory()) return null;
    const entries = fs
      .readdirSync(src)
      .map((name) => {
        const full = path.join(src, name);
        try {
          return { full, stat: fs.statSync(full) };
        } catch {
          return null;
        }
      })
      .filter((e) => e && e.stat.isFile() && e.stat.size > 0);
    if (!entries.length) return null;
    // 多文件时取最大者（安装包通常远大于说明文件）
    entries.sort((a, b) => b.stat.size - a.stat.size);
    return entries[0].full;
  } catch {
    return null;
  }
}

/** 目录源：逐文件复制；exFAT 镜像容器平铺到盘根，PKG 保留套层后由 PKGMANAGER 安装 */
async function downloadLocalDir(item, { updateItem, hooks = null }) {
  const src = localSourcePath(item.source_url);
  const format = normalizeFormat(item.package_format);
  const srcName = path.basename(src);
  let baseDir = item.install_path || process.cwd();
  // exFAT 目录源：游戏目录必须落到 ShadowMount 的 exFAT 根才能被识别（仅真机运行时）；
  // PKG 目录（内含 .pkg）按用户所选盘落盘，之后由 PKGMANAGER 安装；PC 一律落所选目录
  if (!isPcRuntime() && isExfat(format)) {
    baseDir = exfatDir();
  }

  /** 递归收集相对文件清单（跳过隐藏文件/群晖元数据） */
  const collect = (root) => {
    const out = [];
    const walk = (rel) => {
      const abs = rel ? path.join(root, rel) : root;
      let entries;
      try {
        entries = fs.readdirSync(abs, { withFileTypes: true });
      } catch {
        return;
      }
      for (const ent of entries) {
        if (ent.name.startsWith(".") || ent.name === "@eaDir" || ent.name === "#recycle") continue;
        const relChild = rel ? `${rel}/${ent.name}` : ent.name;
        if (ent.isDirectory()) walk(relChild);
        else if (ent.isFile()) out.push(relChild);
      }
    };
    walk("");
    return out;
  };

  const files = collect(src);
  if (!files.length) throw new Error("local_dir_empty");
  /* image → 平铺盘根；folder（eboot+sce_sys）→ 整目录落到 baseDir/<名>/；pkg 同套层 */
  const layout = detectContentLayoutFromFiles(files);
  const flatLayout = layout === "image" && (isExfat(format) || !format);
  const nestedRoot = path.join(baseDir, srcName);
  const destRoot = flatLayout ? baseDir : nestedRoot;

  // 重装：清掉旧套层目录，以及盘根上同名镜像残留
  if (item.was_installed) {
    if (fs.existsSync(nestedRoot)) {
      try {
        fs.rmSync(nestedRoot, { recursive: true, force: true });
      } catch {
        /* 清理失败继续覆盖写 */
      }
    }
    if (flatLayout) {
      for (const rel of files) {
        const leaf = path.basename(rel);
        if (!isImageContainerName(leaf) && !leaf.toLowerCase().endsWith(".txt")) continue;
        const old = path.join(baseDir, leaf);
        if (old === baseDir) continue;
        try {
          if (fs.existsSync(old)) fs.rmSync(old, { force: true });
        } catch {
          /* ignore */
        }
      }
    }
  }
  fs.mkdirSync(destRoot, { recursive: true });
  const sizes = files.map((rel) => fs.statSync(path.join(src, rel)).size);
  const total = sizes.reduce((a, b) => a + b, 0);

  let done = 0;
  let lastReport = done;
  let lastReportAt = Date.now();
  const previewPath = flatLayout
    ? path.join(baseDir, path.basename(files.find((r) => isImageContainerName(path.basename(r))) || files[0]))
    : destRoot;
  updateItem(
    item.id,
    speedPatch(item.id, done, total, {
      status: "downloading",
      final_path: previewPath,
      resume_supported: true,
      error: "",
    }),
  );

  for (let i = 0; i < files.length; i++) {
    if (hooks?.isPaused?.()) {
      clearSpeed(item.id);
      updateItem(item.id, {
        status: "paused",
        bytes_done: done,
        bytes_total: total,
        progress: progressOf(done, total),
        speed_bps: 0,
        eta_seconds: null,
        error: "",
        resume_supported: true,
        final_path: previewPath,
      });
      return { destRoot: previewPath, total, done, paused: true };
    }
    const rel = files[i];
    const target = path.join(destRoot, flatLayout ? path.basename(rel) : rel);
    fs.mkdirSync(path.dirname(target), { recursive: true });
    const srcStat = fs.statSync(path.join(src, rel));

    // 断点续传：目标已完整则跳过
    if (fs.existsSync(target) && fs.statSync(target).size === srcStat.size) {
      done += srcStat.size;
      continue;
    }
    await new Promise((resolve, reject) => {
      const rs = fs.createReadStream(path.join(src, rel));
      const ws = fs.createWriteStream(target);
      const stop = () => {
        try {
          rs.destroy();
        } catch {
          /* ignore */
        }
        try {
          ws.destroy();
        } catch {
          /* ignore */
        }
      };
      hooks?.attachDestroy?.(stop);
      rs.on("data", () => {
        if (hooks?.isPaused?.()) stop();
      });
      rs.on("error", (err) => (hooks?.isPaused?.() ? resolve() : reject(err)));
      ws.on("error", (err) => (hooks?.isPaused?.() ? resolve() : reject(err)));
      ws.on("finish", resolve);
      rs.pipe(ws);
    });
    if (hooks?.isPaused?.()) {
      clearSpeed(item.id);
      updateItem(item.id, {
        status: "paused",
        bytes_done: done,
        bytes_total: total,
        progress: progressOf(done, total),
        speed_bps: 0,
        eta_seconds: null,
        error: "",
        resume_supported: true,
        final_path: previewPath,
      });
      return { destRoot: previewPath, total, done, paused: true };
    }
    done += srcStat.size;
    if (shouldReportProgress(done, lastReport, lastReportAt)) {
      lastReport = done;
      lastReportAt = Date.now();
      updateItem(
        item.id,
        speedPatch(item.id, done, total, { status: "downloading", resume_supported: true }),
      );
    }
  }

  /* 套层兜底：仅镜像容器迁到盘根；文件夹游戏绝不能拆开 */
  let finalPath = flatLayout ? previewPath : destRoot;
  if (!flatLayout && layout !== "folder" && isExfat(format)) {
    const promoted = promoteImagesToDiskRoot(destRoot, baseDir);
    if (promoted.moved && promoted.imagePath) finalPath = promoted.imagePath;
  }

  clearSpeed(item.id);
  updateItem(item.id, {
    status: "done",
    progress: 100,
    bytes_done: done,
    bytes_total: total,
    speed_bps: 0,
    eta_seconds: null,
    final_path: finalPath,
    error: "",
    resume_supported: true,
  });
  return { destRoot: finalPath, total, done };
}

async function downloadLocalFile(item, { updateItem, hooks = null }) {
  const rawSrc = localSourcePath(item.source_url);
  if (!fs.existsSync(rawSrc)) {
    throw new Error("local_file_not_found");
  }
  const rawStat = fs.statSync(rawSrc);
  // 目录源（NAS 转存文件夹如 PS5/extfat/PPSA13197-e）：整目录落盘 + 返回安装信息
  if (rawStat.isDirectory()) {
    return downloadLocalDir(item, { updateItem, hooks });
  }
  const src = resolveLocalSourceFile(rawSrc);
  if (!src) {
    throw new Error("local_file_not_found");
  }
  const srcStat = fs.statSync(src);
  const { finalPath, tempPath } = buildPaths(item.install_path, item.source_url, item.title);
  fs.mkdirSync(path.dirname(tempPath), { recursive: true });

  let bytesDone = 0;
  if (fs.existsSync(tempPath)) {
    bytesDone = fs.statSync(tempPath).size;
  }
  if (fs.existsSync(finalPath) && !fs.existsSync(tempPath)) {
    updateItem(item.id, {
      status: "done",
      progress: 100,
      bytes_done: fs.statSync(finalPath).size,
      bytes_total: fs.statSync(finalPath).size,
      temp_path: tempPath,
      final_path: finalPath,
      resume_supported: true,
      error: "",
    });
    return;
  }
  if (bytesDone > srcStat.size) {
    fs.unlinkSync(tempPath);
    bytesDone = 0;
  }
  if (bytesDone === srcStat.size && bytesDone > 0) {
    fs.renameSync(tempPath, finalPath);
    updateItem(item.id, {
      status: "done",
      progress: 100,
      bytes_done: bytesDone,
      bytes_total: srcStat.size,
      temp_path: tempPath,
      final_path: finalPath,
      resume_supported: true,
      error: "",
    });
    return;
  }

  const total = srcStat.size;
  updateItem(
    item.id,
    speedPatch(item.id, bytesDone, total, {
      status: "downloading",
      temp_path: tempPath,
      final_path: finalPath,
      resume_supported: true,
      error: "",
    }),
  );

  const readStream = fs.createReadStream(src, { start: bytesDone });
  const writeStream = fs.createWriteStream(tempPath, { flags: bytesDone > 0 ? "a" : "w" });
  let written = bytesDone;
  let lastReport = written;
  let lastReportAt = Date.now();

  const stopLocal = () => {
    try {
      readStream.destroy();
    } catch {
      /* ignore */
    }
    try {
      writeStream.destroy();
    } catch {
      /* ignore */
    }
  };
  hooks?.attachDestroy?.(stopLocal);

  await new Promise((resolve, reject) => {
    readStream.on("data", (chunk) => {
      if (hooks?.isPaused?.()) {
        stopLocal();
        resolve();
        return;
      }
      written += chunk.length;
      if (shouldReportProgress(written, lastReport, lastReportAt)) {
        lastReport = written;
        lastReportAt = Date.now();
        updateItem(
          item.id,
          speedPatch(item.id, written, total, {
            status: "downloading",
            resume_supported: true,
          }),
        );
      }
    });
    readStream.on("error", (err) => {
      if (hooks?.isPaused?.()) resolve();
      else reject(err);
    });
    writeStream.on("error", (err) => {
      if (hooks?.isPaused?.()) resolve();
      else reject(err);
    });
    writeStream.on("finish", resolve);
    readStream.pipe(writeStream);
  });

  if (hooks?.isPaused?.() || written < total) {
    clearSpeed(item.id);
    updateItem(item.id, {
      status: "paused",
      bytes_done: written,
      bytes_total: total,
      progress: progressOf(written, total),
      speed_bps: 0,
      eta_seconds: null,
      error: "",
      resume_supported: true,
      temp_path: tempPath,
      final_path: finalPath,
    });
    return;
  }

  fs.renameSync(tempPath, finalPath);
  clearSpeed(item.id);
  updateItem(item.id, {
    status: "done",
    progress: 100,
    bytes_done: written,
    bytes_total: total,
    speed_bps: 0,
    eta_seconds: null,
    temp_path: tempPath,
    final_path: finalPath,
    error: "",
    resume_supported: true,
  });
}

/**
 * content 流下载（与 PS5 真机 ELF 同协议）：
 * GET {content_base}/manifest 拿目录清单 → 逐文件 GET {content_base}/file?rel=… Range 续传。
 * PC 无 SMB 挂载时的 NAS 源兜底；content_origin 可注入直连地址，缺省走 api_origin。
 */
async function fetchContentJson(origin, apiPath, token) {
  let target;
  try {
    target = new URL(apiPath, origin);
  } catch {
    return { ok: false, status: 0, data: { error: "content_origin_invalid" } };
  }
  try {
    const headers = {
      accept: "application/json",
      "x-gamefun-gateway": GATEWAY_SECRET,
      "user-agent": "GameFun-PS5Client/1.0",
      ...getDeviceHeaders(),
    };
    if (token) headers["x-gamefun-license"] = token;
    const { res } = await requestOnce(target, { headers, timeout: 20000 });
    const chunks = [];
    for await (const chunk of res) chunks.push(chunk);
    let data = {};
    try {
      data = JSON.parse(Buffer.concat(chunks).toString("utf8") || "{}");
    } catch {
      data = { error: "content_manifest_invalid" };
    }
    const code = res.statusCode || 0;
    return { ok: code >= 200 && code < 300, status: code, data };
  } catch (error) {
    return { ok: false, status: 0, data: { error: String(error?.message || error) } };
  }
}

async function downloadViaContent(item, { updateItem, favoritesFile, hooks = null }) {
  const gameId = Number(item.game_id) || 0;
  if (!gameId) throw new Error("content_game_id_missing");
  const token = readActiveToken(favoritesFile);
  const contentBase = String(item.content_base || `/api/games/${gameId}/content`).replace(/\/+$/, "");
  const origin = String(item.content_origin || "").trim().replace(/\/+$/, "") || getApiOrigin();

  console.log(`[dl] content manifest fetch ${origin}${contentBase}/manifest`);
  const manifestRes = await fetchContentJson(origin, `${contentBase}/manifest`, token);
  console.log(`[dl] manifest status=${manifestRes.status} ok=${manifestRes.ok}`);
  if (!manifestRes.ok) {
    throw new Error(
      `content_manifest_http_${manifestRes.status || 0}:${manifestRes.data?.error || "unavailable"}`,
    );
  }
  const manifest = manifestRes.data || {};
  const files = (Array.isArray(manifest.files) ? manifest.files : [])
    .map((f) => ({ rel: String(f?.path || ""), size: Math.max(0, Number(f?.size) || 0) }))
    .filter((f) => f.rel && !f.rel.split("/").includes(".."));
  if (!files.length) throw new Error("content_manifest_empty");

  const layout = String(manifest.content_layout || detectContentLayoutFromFiles(files.map((f) => f.rel)));
  const format = normalizeFormat(item.package_format || manifest.package_format);
  const rootIsDir = manifest.root_is_dir !== false;
  const folderName = sanitizeName(manifest.folder || manifest.root_name || `game_${gameId}`);
  let baseDir = item.install_path || process.cwd();
  // 与本地目录源/真机一致：exFAT 落 ShadowMount 根（仅真机运行时）
  if (!isPcRuntime() && isExfat(format)) baseDir = exfatDir();
  const flatLayout = layout === "image" && rootIsDir && (isExfat(format) || !format);
  const destRoot = rootIsDir ? (flatLayout ? baseDir : path.join(baseDir, folderName)) : baseDir;
  fs.mkdirSync(destRoot, { recursive: true });

  const total = Number(manifest.total_bytes) || files.reduce((a, f) => a + f.size, 0);
  const previewPath = flatLayout
    ? path.join(destRoot, path.basename(files.find((f) => isImageContainerName(path.basename(f.rel)))?.rel || files[0].rel))
    : rootIsDir && !flatLayout
      ? destRoot
      : path.join(destRoot, path.basename(files[0].rel));
  updateItem(
    item.id,
    speedPatch(item.id, 0, total, {
      status: "downloading",
      final_path: previewPath,
      resume_supported: true,
      error: "",
    }),
  );

  let done = 0;
  let lastReport = 0;
  let lastReportAt = Date.now();

  const markPaused = () => {
    clearSpeed(item.id);
    updateItem(item.id, {
      status: "paused",
      bytes_done: done,
      bytes_total: total,
      progress: progressOf(done, total),
      speed_bps: 0,
      eta_seconds: null,
      error: "",
      resume_supported: true,
      final_path: previewPath,
    });
  };

  for (const file of files) {
    if (hooks?.isPaused?.()) {
      markPaused();
      return;
    }
    const target = path.join(destRoot, flatLayout ? path.basename(file.rel) : file.rel);
    fs.mkdirSync(path.dirname(target), { recursive: true });

    // 单文件断点续传：已完整跳过；半成品从当前 size 续传
    let offset = 0;
    if (fs.existsSync(target)) {
      const have = fs.statSync(target).size;
      if (file.size > 0 && have === file.size) {
        done += file.size;
        continue;
      }
      offset = file.size > 0 ? Math.min(have, file.size) : have;
    }

    const url = new URL(`${contentBase}/file`, origin);
    url.searchParams.set("rel", file.rel);
    const headers = {
      accept: "*/*",
      "user-agent": "Mozilla/5.0 (PlayStation; PlayStation 5) AppleWebKit/605.1.15",
      "x-gamefun-gateway": GATEWAY_SECRET,
      ...getDeviceHeaders(),
    };
    if (token) headers["x-gamefun-license"] = token;

    const remaining = file.size > 0 ? file.size - offset : 0;
    const useMulti =
      CONTENT_PARALLEL > 1 && file.size > 0 && remaining >= CONTENT_PARALLEL_MIN_BYTES;

    let written = offset;
    const report = (absoluteWritten) => {
      written = absoluteWritten;
      const overall = done + written;
      if (shouldReportProgress(overall, lastReport, lastReportAt)) {
        lastReport = overall;
        lastReportAt = Date.now();
        updateItem(
          item.id,
          speedPatch(item.id, overall, total, {
            status: "downloading",
            resume_supported: true,
            channels: useMulti ? CONTENT_PARALLEL : 1,
          }),
        );
      }
    };

    let ranMulti = false;
    if (useMulti) {
      console.log(
        `[dl] multi-range x${CONTENT_PARALLEL} ${file.rel} remaining=${(remaining / 1024 / 1024).toFixed(0)}MB`,
      );
      let filePos = offset;
      try {
        const result = await downloadFileMultiRange(url, target, {
          baseOffset: offset,
          fileSize: file.size,
          headers,
          parallel: CONTENT_PARALLEL,
          hooks,
          onChunk: (len) => {
            filePos += len;
            report(filePos);
          },
        });
        ranMulti = true;
        written = result.written;
        if (hooks?.isPaused?.() || result.paused) {
          done += written;
          markPaused();
          return;
        }
        if (written < file.size) {
          done += written;
          markPaused();
          return;
        }
        done += written;
      } catch (err) {
        const msg = String(err?.message || err || "");
        // 旧 NAS 仍是 weight(10/min) 时多连接会 429：回退单通道，避免下不动
        if (/content_file_http_429|rate_limited/.test(msg)) {
          console.warn(`[dl] multi-range hit rate limit, fallback single: ${msg}`);
          // multi 失败时已按连续前缀截断；用落盘尺寸续传，避免空洞
          try {
            offset = fs.existsSync(target) ? fs.statSync(target).size : offset;
          } catch {
            offset = filePos > offset ? filePos : offset;
          }
          ranMulti = false;
        } else {
          throw err;
        }
      }
    }
    if (!ranMulti) {
      if (offset > 0) headers.range = `bytes=${offset}-`;
      const { res } = await requestOnce(url, { headers, timeout: 60000 });
      const code = res.statusCode || 0;
      if (code === 416 && offset >= file.size && file.size > 0) {
        res.resume();
        done += file.size;
        continue;
      }
      if (code === 403) {
        res.resume();
        throw new Error("download_restricted");
      }
      if (!(code === 200 || code === 206)) {
        res.resume();
        throw new Error(`content_file_http_${code}`);
      }
      const append = code === 206 && offset > 0;
      written = append ? offset : 0;
      if (!append) offset = 0;
      const stream = fs.createWriteStream(target, { flags: append ? "a" : "w" });
      await pumpStreamToFile(res, stream, {
        hooks,
        onChunk: (len) => {
          written += len;
          report(written);
        },
      });

      if (hooks?.isPaused?.()) {
        done += written;
        markPaused();
        return;
      }
      if (file.size > 0 && written < file.size) {
        done += written;
        markPaused();
        return;
      }
      done += written;
    }
    if (shouldReportProgress(done, lastReport, lastReportAt)) {
      lastReport = done;
      lastReportAt = Date.now();
      updateItem(
        item.id,
        speedPatch(item.id, done, total, { status: "downloading", resume_supported: true }),
      );
    }
  }

  /* 套层兜底：与本地目录源一致，仅镜像容器迁到盘根；文件夹游戏绝不拆开 */
  let finalPath = previewPath;
  if (!flatLayout && rootIsDir && layout !== "folder" && !isPcRuntime() && isExfat(format)) {
    const promoted = promoteImagesToDiskRoot(destRoot, baseDir);
    if (promoted.moved && promoted.imagePath) finalPath = promoted.imagePath;
  }

  clearSpeed(item.id);
  updateItem(item.id, {
    status: "done",
    progress: 100,
    bytes_done: done,
    bytes_total: total || done,
    speed_bps: 0,
    eta_seconds: null,
    final_path: finalPath,
    error: "",
    resume_supported: true,
  });
}

async function downloadOne(item, { updateItem, favoritesFile, hooks = null }) {
  if (!item?.source_url) {
    updateItem(item.id, {
      status: "waiting_channel",
      error: "download_not_configured",
      progress: 0,
    });
    return;
  }

  if (isLocalSource(item.source_url)) {
    const raw = localSourcePath(item.source_url);
    if (fs.existsSync(raw)) {
      await downloadLocalFile(item, { updateItem, hooks });
      return;
    }
    // PC 没挂 SMB / 非群晖本机：本地路径不可达 → 回退 content 流（与 PS5 真机同协议）
    if (item.content_base || Number(item.game_id) > 0) {
      await downloadViaContent(item, { updateItem, favoritesFile, hooks });
      return;
    }
    throw new Error("local_file_not_found");
  }

  const { finalPath, tempPath } = buildPaths(item.install_path, item.source_url, item.title);
  fs.mkdirSync(path.dirname(tempPath), { recursive: true });

  const info = await headInfo(item.source_url);
  let bytesDone = 0;
  if (fs.existsSync(tempPath)) {
    bytesDone = fs.statSync(tempPath).size;
  }
  if (fs.existsSync(finalPath) && !fs.existsSync(tempPath)) {
    updateItem(item.id, {
      status: "done",
      progress: 100,
      bytes_done: fs.statSync(finalPath).size,
      bytes_total: fs.statSync(finalPath).size,
      temp_path: tempPath,
      final_path: finalPath,
      error: "",
    });
    return;
  }

  // 服务端不支持 Range 但本地已有半成品：只能重来，避免拼坏文件
  if (bytesDone > 0 && !info.resumeSupported) {
    fs.unlinkSync(tempPath);
    bytesDone = 0;
  }

  const estimatedTotal =
    Number(item.bytes_total) > 0
      ? Number(item.bytes_total)
      : Number(item.size_mb) > 0
        ? Math.round(Number(item.size_mb) * 1024 * 1024)
        : 0;
  const bytesTotal = info.bytesTotal || estimatedTotal || 0;
  updateItem(
    item.id,
    speedPatch(item.id, bytesDone, bytesTotal, {
      status: "downloading",
      temp_path: tempPath,
      final_path: finalPath,
      resume_supported: info.resumeSupported,
      etag: info.etag || item.etag || "",
      error: "",
    }),
  );

  const headers = {
    "user-agent": "GameFun-PS5Client/1.0",
    accept: "*/*",
  };
  if (info.resumeSupported && bytesDone > 0) {
    headers.range = `bytes=${bytesDone}-`;
  }

  const { res } = await requestOnce(item.source_url, { method: "GET", headers, timeout: 60000 });
  const code = res.statusCode || 0;
  if (code === 416) {
    // 已完整
    res.resume();
    if (fs.existsSync(tempPath)) {
      fs.renameSync(tempPath, finalPath);
    }
    updateItem(item.id, {
      status: "done",
      progress: 100,
      bytes_done: bytesTotal || bytesDone,
      bytes_total: bytesTotal || bytesDone,
      error: "",
    });
    return;
  }
  if (!(code === 200 || code === 206)) {
    res.resume();
    throw new Error(`http_${code}`);
  }

  // 若返回 200 且我们请求了 Range，说明未支持，从 0 重写
  const append = code === 206;
  if (!append && bytesDone > 0 && fs.existsSync(tempPath)) {
    fs.unlinkSync(tempPath);
    bytesDone = 0;
  }

  const totalFromHeader = Number(res.headers["content-range"]?.split("/")?.[1] || 0);
  const contentLength = Number(res.headers["content-length"] || 0);
  let total = bytesTotal;
  if (totalFromHeader > 0) total = totalFromHeader;
  else if (!append && contentLength > 0) total = contentLength;
  else if (append && contentLength > 0) total = bytesDone + contentLength;

  // 无 Content-Length 时，用目录里的 size_mb 作预估总量（用于 ETA）
  if (!(total > 0) && Number(item.size_mb) > 0) {
    total = Math.round(Number(item.size_mb) * 1024 * 1024);
  }

  const stream = fs.createWriteStream(tempPath, { flags: append ? "a" : "w" });
  let written = bytesDone;
  let lastReport = written;
  let lastReportAt = Date.now();
  const pumped = await pumpStreamToFile(res, stream, {
    hooks,
    onChunk: (len) => {
      written += len;
      if (shouldReportProgress(written, lastReport, lastReportAt)) {
        lastReport = written;
        lastReportAt = Date.now();
        updateItem(
          item.id,
          speedPatch(item.id, written, total, {
            status: "downloading",
            resume_supported: true,
          }),
        );
      }
    },
  });

  // 停滞/连接被掐断且没下完：不能误判完成（尤其无总量时），保留断点置 paused
  if (pumped.stalled && (!(total > 0) || written < total)) {
    clearSpeed(item.id);
    updateItem(item.id, {
      status: "paused",
      bytes_done: written,
      bytes_total: total,
      progress: progressOf(written, total),
      speed_bps: 0,
      eta_seconds: null,
      error: "",
      resume_supported: true,
      temp_path: tempPath,
      final_path: finalPath,
    });
    return;
  }

  if (hooks?.isPaused?.() || (total > 0 && written < total)) {
    clearSpeed(item.id);
    updateItem(item.id, {
      status: "paused",
      bytes_done: written,
      bytes_total: total,
      progress: progressOf(written, total),
      speed_bps: 0,
      eta_seconds: null,
      error: "",
      resume_supported: true,
      temp_path: tempPath,
      final_path: finalPath,
    });
    return;
  }

  fs.renameSync(tempPath, finalPath);
  clearSpeed(item.id);
  updateItem(item.id, {
    status: "done",
    progress: 100,
    bytes_done: written,
    bytes_total: total || written,
    speed_bps: 0,
    eta_seconds: null,
    temp_path: tempPath,
    final_path: finalPath,
    error: "",
    resume_supported: info.resumeSupported,
  });
}

function createDownloadController({ queueFile, notesFile, favoritesFile, readQueue, writeQueue, pushNote }) {
  const MAX_ACTIVE = 1; // 排队：同时只跑一个下载，其余保持 queued
  /** @type {Map<string, { aborted: boolean, destroy: null | (() => void) }>} */
  const controllers = new Map();

  function updateItem(id, patch) {
    const data = readQueue();
    const items = data.items || [];
    const idx = items.findIndex((row) => row.id === id);
    if (idx < 0) return null;
    const next = {
      ...items[idx],
      ...patch,
      updated_at: new Date().toISOString(),
    };
    if (next.bytes_total > 0) {
      next.progress = progressOf(next.bytes_done || 0, next.bytes_total);
    }
    items[idx] = next;
    data.items = items;
    writeQueue(data);

    const token = readActiveToken(favoritesFile);
    if (next.cloud_id) {
      cloudPatch(
        next.cloud_id,
        {
          status: next.status,
          progress: next.progress,
          bytes_done: next.bytes_done || 0,
          bytes_total: next.bytes_total || 0,
          etag: next.etag || "",
          temp_path: next.temp_path || "",
          final_path: next.final_path || "",
          source_url: next.source_url || "",
          resume_supported: !!next.resume_supported,
          error: next.error || "",
        },
        token,
      );
    }
    return next;
  }

  async function ensureCloud(item) {
    if (item.cloud_id) return item;
    const token = readActiveToken(favoritesFile);
    const cloud = await cloudCreate(
      {
        game_id: item.game_id,
        client_job_id: item.id,
        title: item.title,
        cover_url: item.cover_url,
        source_url: item.source_url,
        install_path: item.install_path,
        temp_path: item.temp_path,
        final_path: item.final_path,
        target_id: item.target_id,
        target_label: item.target_label,
        status: item.status,
        progress: item.progress || 0,
        bytes_done: item.bytes_done || 0,
        bytes_total: item.bytes_total || 0,
        size_mb: item.size_mb || 0,
        etag: item.etag || "",
        resume_supported: !!item.resume_supported,
        error: item.error || "",
      },
      token,
    );
    if (cloud?.id) {
      return updateItem(item.id, { cloud_id: cloud.id }) || { ...item, cloud_id: cloud.id };
    }
    return item;
  }

  async function start(itemId) {
    if (running.has(itemId)) return;
    if (running.size >= MAX_ACTIVE) {
      // 被并发上限挡住：稍后重试，避免任务卡在 queued 没人唤醒
      schedulePump(2000);
      return;
    }
    const data = readQueue();
    let item = (data.items || []).find((row) => row.id === itemId);
    if (!item) return;
    // paused 必须用户点「继续」才会再跑；不要自动捞起
    if (!["queued", "downloading"].includes(item.status)) return;
    if (!item.source_url) return;
    console.log(`[dl] start ${itemId} (${item.title || item.game_id})`);
    const ctl = { aborted: false, destroy: null };
    controllers.set(itemId, ctl);
    running.set(itemId, true);
    const hooks = {
      isPaused: () => {
        if (ctl.aborted) return true;
        const latest = (readQueue().items || []).find((row) => row.id === itemId);
        return latest?.status === "paused";
      },
      attachDestroy: (fn) => {
        ctl.destroy = fn;
      },
    };
    try {
      item = await ensureCloud(item);
      console.log(`[dl] cloud ensured ${itemId}, fetching source…`);
      await downloadOne(item, { updateItem, favoritesFile, hooks });
      console.log(`[dl] downloadOne returned ${itemId}`);
      let latest = (readQueue().items || []).find((row) => row.id === itemId);
      if (latest?.status === "done") {
        let installResult = null;
        try {
          installResult = await finalizePs5Install(latest);
          if (installResult) {
            latest =
              updateItem(itemId, {
                install_mode: installResult.mode || "",
                install_ok: !!installResult.ok,
                install_message: String(installResult.message || "").slice(0, 500),
                exfat_dir: installResult.exfat_dir || "",
                addon_fail_reason: String(installResult.addon_fail_reason || "").slice(0, 500),
                addon_fail_paths: String(installResult.addon_fail_paths || "").slice(0, 1600),
              }) || latest;
          }
        } catch (error) {
          installResult = {
            ok: false,
            mode: normalizeFormat(latest.package_format),
            message: String(error?.message || error || "install_failed"),
          };
          updateItem(itemId, {
            install_ok: false,
            install_message: installResult.message.slice(0, 500),
          });
        }

        const format = normalizeFormat(latest.package_format);
        if (!isPcRuntime() && isExfat(format)) {
          const reinstall = latest.was_installed ? "（重装：覆盖旧目录）" : "";
          pushNote(notesFile, {
            type: "install",
            title: "exFAT：请放到指定目录",
            body:
              (installResult?.message || `请将《${latest.title}》放到 exFAT 目录后重启 ShadowMount`) + reinstall,
            href: "/downloads",
          });
        } else if (installResult && !installResult.skipped) {
          const addonPending = !!(installResult.ok && installResult.addon_fail_paths);
          pushNote(notesFile, {
            type: "install",
            title: installResult.ok
              ? addonPending
                ? "本体已安装，附加内容待重试"
                : installResult.mode === "pkgmanager_plugin"
                  ? "Pkgmanager 安装完成"
                  : installResult.mode === "shadowmount_packages"
                    ? "ShadowMount+ 安装完成"
                    : "PKG 安装完成"
              : "PKG 安装失败",
            body: installResult.message || `《${latest.title}》`,
            href: "/downloads",
          });
        } else {
          pushNote(notesFile, {
            type: "download",
            title: "下载完成",
            body: `《${latest.title}》已保存到 ${latest.final_path || latest.install_path}`,
            href: "/downloads",
          });
        }
      }
    } catch (error) {
      console.error(`[dl] error ${itemId}:`, error?.message || error);
      const latest = (readQueue().items || []).find((row) => row.id === itemId);
      if (ctl.aborted || latest?.status === "paused") {
        updateItem(itemId, {
          status: "paused",
          speed_bps: 0,
          eta_seconds: null,
          error: "",
          resume_supported: true,
        });
      } else {
        updateItem(itemId, {
          status: "failed",
          error: String(error?.message || error || "download_failed").slice(0, 500),
        });
        pushNote(notesFile, {
          type: "download",
          title: "下载失败",
          body: `任务 ${itemId}：${String(error?.message || error)}。若支持断点，可再次开始续传。`,
          href: "/downloads",
        });
      }
    } finally {
      console.log(`[dl] finish ${itemId}`);
      controllers.delete(itemId);
      running.delete(itemId);
      pumpQueue();
    }
  }

  function pauseItem(itemId) {
    const hit = (readQueue().items || []).find((row) => row.id === itemId);
    if (!hit) return { ok: false, error: "queue_item_not_found" };
    if (!["downloading", "queued"].includes(hit.status)) {
      return { ok: false, error: "not_pausable", status: hit.status };
    }
    updateItem(itemId, {
      status: "paused",
      speed_bps: 0,
      eta_seconds: null,
      error: "",
      resume_supported: true,
    });
    const ctl = controllers.get(itemId);
    if (ctl) {
      ctl.aborted = true;
      try {
        ctl.destroy?.();
      } catch {
        /* ignore */
      }
    }
    return { ok: true, id: itemId, status: "paused" };
  }

  /** 取消任务：先中止并移出队列（立刻回包），清理放到微任务，避免大目录删除拖超时 */
  function cancelItem(itemId) {
    const data = readQueue();
    const items = data.items || [];
    const hit = items.find((row) => row.id === itemId);
    if (!hit) return { ok: false, error: "queue_item_not_found" };
    if (hit.status === "done") {
      return { ok: false, error: "not_cancellable", status: hit.status };
    }
    const ctl = controllers.get(itemId);
    if (ctl) {
      ctl.aborted = true;
      try {
        ctl.destroy?.();
      } catch {
        /* ignore */
      }
    }
    const snapshot = { ...hit };
    data.items = items.filter((row) => row.id !== itemId);
    writeQueue(data);
    clearSpeed(itemId);
    controllers.delete(itemId);
    running.delete(itemId);
    pumpQueue();
    setImmediate(() => {
      try {
        cleanupDownloadArtifacts(snapshot);
      } catch {
        /* ignore */
      }
    });
    return {
      ok: true,
      cancelled: true,
      id: itemId,
      cleaned: [],
      items: data.items,
      active: data.items.filter((item) =>
        ["queued", "downloading", "paused", "waiting_channel"].includes(item.status),
      ).length,
    };
  }

  let pumpTimer = null;
  function schedulePump(delayMs) {
    if (pumpTimer) return;
    pumpTimer = setTimeout(() => {
      pumpTimer = null;
      pumpQueue();
    }, delayMs);
  }

  function pumpQueue() {
    if (running.size >= MAX_ACTIVE) return;
    const data = readQueue();
    // 仅自动跑 queued / 中断残留的 downloading；paused 等用户点继续
    const pending = (data.items || []).filter(
      (item) =>
        item.source_url &&
        ["downloading", "queued"].includes(item.status) &&
        !running.has(item.id),
    );
    pending.sort((a, b) => {
      const rank = (s) => (s === "downloading" ? 0 : 1);
      const d = rank(a.status) - rank(b.status);
      if (d !== 0) return d;
      return String(a.created_at || "").localeCompare(String(b.created_at || ""));
    });
    const next = pending[0];
    if (next) start(next.id);
  }

  function resumePending() {
    // 启动时：把残留 downloading 收回队列；paused 保持暂停；按 game_id 去重
    const data = readQueue();
    const seen = new Set();
    const kept = [];
    let changed = false;
    for (const item of data.items || []) {
      const gid = Number(item.game_id) || 0;
      if (gid > 0) {
        if (seen.has(gid)) {
          changed = true;
          continue;
        }
        seen.add(gid);
      }
      if (item.status === "downloading") {
        changed = true;
        kept.push({
          ...item,
          status: "paused",
          speed_bps: 0,
          eta_seconds: null,
          resume_supported: true,
          error: "",
        });
      } else {
        kept.push(item);
      }
    }
    if (changed) writeQueue({ ...data, items: kept });
    pumpQueue();
  }

  return {
    start,
    pauseItem,
    cancelItem,
    pumpQueue,
    resumePending,
    updateItem,
    ensureCloud,
    TEMP_SUFFIX,
    buildPaths,
    cleanupDownloadArtifacts,
  };
}

export {
  TEMP_SUFFIX,
  CONTENT_PARALLEL,
  buildPaths,
  cleanupDownloadArtifacts,
  createDownloadController,
  guessFilename,
};
