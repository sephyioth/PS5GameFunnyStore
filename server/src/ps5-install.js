/**
 * PS5 本机安装助手：
 * - PKG / FPKG → 优先 Pkgmanager 插件 :8844 /api/queue，其次 ShadowMount+ packages/install
 * - 安装成功后删除本机 PKG 源文件以释放空间
 * - exFAT → 通知用户放到指定目录，并尝试重启 ShadowMount
 */
import { spawn } from "node:child_process";
import fs from "node:fs";
import http from "node:http";
import https from "node:https";
import path from "node:path";

const DEFAULT_EXFAT_DIR = "/mnt/usb0/exFAT";
function normalizeFormat(raw) {
  const text = String(raw || "")
    .trim()
    .toLowerCase()
    .replace(/\s+/g, "");
  if (!text) return "";
  if (text.includes("exfat") || text.includes("ex-fat") || text.includes("文件夹")) {
    return "exfat";
  }
  if (text.includes("fpkg") || text.includes("fakepkg")) {
    return "fpkg";
  }
  if (text.includes("pkg")) {
    return "pkg";
  }
  return text;
}

function isPkgLike(format) {
  return format === "pkg" || format === "fpkg";
}

function isExfat(format) {
  return format === "exfat";
}

function isImageContainerName(name) {
  const low = String(name || "")
    .trim()
    .toLowerCase();
  return [".exfat", ".ffpkg", ".ffpfs", ".ffpfsc"].some((ext) => low.endsWith(ext));
}

/** 解压后的文件夹游戏：根目录有 eboot.bin + sce_sys */
function isFolderGameDir(dirPath) {
  try {
    const root = String(dirPath || "");
    if (!root || !fs.existsSync(root) || !fs.statSync(root).isDirectory()) return false;
    const eboot = path.join(root, "eboot.bin");
    const sce = path.join(root, "sce_sys");
    return fs.existsSync(eboot) && fs.existsSync(sce) && fs.statSync(sce).isDirectory();
  } catch {
    return false;
  }
}

function detectContentLayoutFromFiles(files) {
  const rels = (files || []).map((r) => String(r || "").replace(/\\/g, "/")).filter(Boolean);
  if (rels.some((r) => r.toLowerCase().endsWith(".pkg"))) return "pkg";
  if (rels.some((r) => isImageContainerName(r.split("/")[0] || ""))) return "image";
  const names = new Set(rels.map((r) => r.split("/").pop().toLowerCase()));
  const hasEboot = names.has("eboot.bin");
  const hasSce = rels.some((r) => r === "sce_sys" || r.startsWith("sce_sys/"));
  if (hasEboot && hasSce) return "folder";
  return rels.length ? "folder" : "file";
}

/**
 * 把套层目录里的镜像容器（及同级 .txt）提升到盘根，再尽量删空壳。
 * @returns {{ moved: boolean, imagePath: string }}
 */
function promoteImagesToDiskRoot(gameRoot, destRoot) {
  const root = String(gameRoot || "");
  const dest = String(destRoot || "");
  if (!root || !dest || root === dest) return { moved: false, imagePath: "" };
  if (!fs.existsSync(root)) return { moved: false, imagePath: "" };
  let moved = false;
  let imagePath = "";
  let entries = [];
  try {
    entries = fs.readdirSync(root, { withFileTypes: true });
  } catch {
    return { moved: false, imagePath: "" };
  }
  for (const ent of entries) {
    if (!ent.isFile()) continue;
    const isImg = isImageContainerName(ent.name);
    const isTxt = ent.name.toLowerCase().endsWith(".txt");
    if (!isImg && !isTxt) continue;
    const src = path.join(root, ent.name);
    const dst = path.join(dest, ent.name);
    try {
      if (fs.existsSync(dst) && fs.statSync(dst).size === fs.statSync(src).size) {
        fs.unlinkSync(src);
      } else {
        fs.renameSync(src, dst);
      }
      moved = true;
      if (isImg && !imagePath) imagePath = dst;
    } catch {
      /* 跨设备 rename 失败则保留原位 */
    }
  }
  if (moved) {
    try {
      const left = fs.readdirSync(root).filter((n) => n !== "." && n !== "..");
      if (left.length === 0) fs.rmSync(root, { recursive: true, force: true });
    } catch {
      /* ignore */
    }
  }
  return { moved, imagePath };
}

function resolvePkgManager() {
  const explicit = String(process.env.PS5_PKGMANAGER || "").trim();
  if (explicit) {
    if (explicit.includes("/") || explicit.includes("\\")) {
      return fs.existsSync(explicit) ? explicit : "";
    }
    return explicit;
  }
  const candidates = [
    "/data/homebrew/PKGMANAGER/PKGMANAGER",
    "/data/homebrew/PKGManager/PKGManager",
    "/user/data/homebrew/PKGMANAGER/PKGMANAGER",
  ];
  for (const candidate of candidates) {
    if (fs.existsSync(candidate)) return candidate;
  }
  // 仅在真机存储模式下才回退到 PATH 命令名，避免 PC 开发误调用
  const mode = String(process.env.PS5_CLIENT_STORAGE_MODE || "").trim().toLowerCase();
  if (mode === "ps5") return "PKGMANAGER";
  return "";
}

function runCommand(command, args, { cwd, timeoutMs = 120000 } = {}) {
  return new Promise((resolve) => {
    if (!command) {
      resolve({ ok: false, code: -1, stdout: "", stderr: "command_missing" });
      return;
    }
    const child = spawn(command, args, {
      cwd,
      env: process.env,
      stdio: ["ignore", "pipe", "pipe"],
    });
    let stdout = "";
    let stderr = "";
    const timer = setTimeout(() => {
      try {
        child.kill("SIGKILL");
      } catch {
        /* ignore */
      }
    }, timeoutMs);
    child.stdout.on("data", (chunk) => {
      stdout += String(chunk);
    });
    child.stderr.on("data", (chunk) => {
      stderr += String(chunk);
    });
    child.on("error", (error) => {
      clearTimeout(timer);
      resolve({
        ok: false,
        code: -1,
        stdout,
        stderr: String(error?.message || error),
      });
    });
    child.on("close", (code) => {
      clearTimeout(timer);
      resolve({
        ok: code === 0,
        code: code ?? -1,
        stdout: stdout.slice(0, 4000),
        stderr: stderr.slice(0, 4000),
      });
    });
  });
}

function ensureDir(dirPath) {
  try {
    fs.mkdirSync(dirPath, { recursive: true });
    return true;
  } catch {
    return false;
  }
}

function exfatDir() {
  const configured = String(process.env.PS5_EXFAT_DIR || "").trim();
  return configured || DEFAULT_EXFAT_DIR;
}

/** PC 调试运行时（无 PS5 挂载点）：只落盘，不触发真机安装动作 */
function isPcRuntime() {
  const forced = String(process.env.PS5_CLIENT_STORAGE_MODE || "").trim().toLowerCase();
  if (forced === "pc") return true;
  if (forced === "ps5") return false;
  return !(
    fs.existsSync("/data/homebrew") ||
    fs.existsSync("/mnt/ext1") ||
    fs.existsSync("/mnt/usb0")
  );
}

function shadowMountApiOrigin() {
  return String(process.env.SHADOWMOUNT_API_ORIGIN || process.env.PS5_SHADOWMOUNT_API || "")
    .trim()
    .replace(/\/+$/, "") || "http://127.0.0.1:10101";
}

/** Pkgmanager 插件（PLK）默认本机 :8844 */
function pkgManagerApiOrigin() {
  return String(process.env.PKGMANAGER_API_ORIGIN || process.env.PS5_PKGMANAGER_API || "")
    .trim()
    .replace(/\/+$/, "") || "http://127.0.0.1:8844";
}

function httpJsonRequest(origin, apiPath, { method = "GET", payload = null, timeoutMs = 8000 } = {}) {
  let url;
  try {
    url = new URL(`${origin}${apiPath.startsWith("/") ? apiPath : `/${apiPath}`}`);
  } catch {
    return Promise.resolve({
      ok: false,
      error: "origin_invalid",
      origin,
      status: 0,
      data: {},
    });
  }
  const lib = url.protocol === "https:" ? https : http;
  const body = payload == null ? null : JSON.stringify(payload);
  return new Promise((resolve) => {
    const req = lib.request(
      {
        protocol: url.protocol,
        hostname: url.hostname,
        port: url.port || (url.protocol === "https:" ? 443 : 80),
        path: `${url.pathname}${url.search || ""}`,
        method,
        headers: {
          accept: "application/json",
          connection: "close",
          ...(body
            ? {
                "content-type": "application/json",
                "content-length": Buffer.byteLength(body),
              }
            : {}),
        },
        timeout: timeoutMs,
      },
      (res) => {
        const chunks = [];
        res.on("data", (c) => chunks.push(c));
        res.on("end", () => {
          const raw = Buffer.concat(chunks).toString("utf8");
          let data = {};
          try {
            data = raw ? JSON.parse(raw) : {};
          } catch {
            data = { raw: raw.slice(0, 500) };
          }
          const code = res.statusCode || 0;
          resolve({
            ok: code > 0 && code < 400,
            status: code,
            origin,
            data,
            error: code >= 400 ? `http_${code}` : "",
          });
        });
      },
    );
    req.on("timeout", () => {
      req.destroy();
      resolve({ ok: false, error: "http_timeout", origin, status: 0, data: {} });
    });
    req.on("error", (err) => {
      resolve({
        ok: false,
        error: String(err?.message || err),
        origin,
        status: 0,
        data: {},
      });
    });
    if (body) req.write(body);
    req.end();
  });
}

/** ShadowMountPlus HTTP POST JSON（本机 :10101） */
function shadowMountJsonPost(apiPath, payload, timeoutMs = 8000) {
  const origin = shadowMountApiOrigin();
  let url;
  try {
    url = new URL(`${origin}${apiPath.startsWith("/") ? apiPath : `/${apiPath}`}`);
  } catch {
    return Promise.resolve({
      ok: false,
      error: "shadowmount_api_origin_invalid",
      origin,
      status: 0,
      data: {},
    });
  }
  const lib = url.protocol === "https:" ? https : http;
  const body = JSON.stringify(payload ?? {});
  return new Promise((resolve) => {
    const req = lib.request(
      {
        protocol: url.protocol,
        hostname: url.hostname,
        port: url.port || (url.protocol === "https:" ? 443 : 80),
        path: `${url.pathname}${url.search || ""}`,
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
          let data = {};
          try {
            data = raw ? JSON.parse(raw) : {};
          } catch {
            data = { raw: raw.slice(0, 500) };
          }
          const code = res.statusCode || 0;
          resolve({
            ok: code > 0 && code < 400 && Number(data.status ?? 0) === 0,
            status: code,
            origin,
            data,
            error: code >= 400 ? `http_${code}` : "",
          });
        });
      },
    );
    req.on("timeout", () => {
      req.destroy();
      resolve({ ok: false, error: "shadowmount_http_timeout", origin, status: 0, data: {} });
    });
    req.on("error", (err) => {
      resolve({
        ok: false,
        error: String(err?.message || err),
        origin,
        status: 0,
        data: {},
      });
    });
    req.write(body);
    req.end();
  });
}

/** 通知 ShadowMountPlus 重新扫描镜像（优先于杀进程/找旧版二进制） */
async function requestShadowMountScan(timeoutMs = 8000) {
  const res = await shadowMountJsonPost("/api/v1/scan", { force: true }, timeoutMs);
  const data = res.data || {};
  const queued = !!(data.scan_queued || data.queued || data.status === 0);
  return {
    ok: res.ok || (res.status > 0 && res.status < 400 && (queued || res.status === 200)),
    status: res.status,
    origin: res.origin,
    data,
    mode: "api_scan",
    error: res.error || "",
  };
}

function sleepMs(ms) {
  return new Promise((resolve) => setTimeout(resolve, ms));
}

/**
 * 通过 ShadowMountPlus /api/v1/packages/install 安装单个 .pkg，并轮询 storage/status。
 * 成功后可选删除源文件（及空父目录）。
 */
async function installWithShadowMountPkg(filePath, { deleteSource = true, pollMs = 2000, timeoutMs = 7200000 } = {}) {
  const pkgPath = String(filePath || "").trim();
  if (!pkgPath) {
    return { ok: false, error: "pkg_path_empty", mode: "shadowmount_packages" };
  }
  const start = await shadowMountJsonPost("/api/v1/packages/install", { path: pkgPath }, 15000);
  if (!start.ok && !(start.status > 0 && start.status < 400 && start.data?.job_id)) {
    return {
      ok: false,
      error: start.error || start.data?.error || "packages_install_failed",
      mode: "shadowmount_packages",
      origin: start.origin,
      status: start.status,
      data: start.data,
      path: pkgPath,
    };
  }

  const jobId = Number(start.data?.job_id || 0);
  const deadline = Date.now() + timeoutMs;
  let last = start.data || {};
  while (Date.now() < deadline) {
    await sleepMs(pollMs);
    const st = await shadowMountJsonPost("/api/v1/games/storage/status", {}, 10000);
    if (st.data && typeof st.data === "object") last = st.data;
    const active = !!last.active;
    const state = String(last.state || "").toLowerCase();
    if (!active) {
      const failed = state === "failed" || state === "cancelled" || state === "canceled";
      const ok = !failed && (state === "idle" || state === "completed" || state === "done" || state === "" || Number(last.result_status || 0) === 0);
      const result = {
        ok,
        mode: "shadowmount_packages",
        path: pkgPath,
        job_id: jobId || last.job_id || 0,
        state,
        title_id: last.title_id || "",
        title_name: last.title_name || "",
        progress_percent: Number(last.progress_percent || 0),
        result_error: last.result_error || "",
        origin: start.origin,
        job: last,
      };
      if (!ok) {
        result.error = last.result_error || last.result_error_reason || `job_${state || "failed"}`;
        return result;
      }
      if (deleteSource) {
        result.cleanup = await deleteShadowMountSource(pkgPath);
      }
      return result;
    }
  }
  return {
    ok: false,
    error: "packages_install_timeout",
    mode: "shadowmount_packages",
    path: pkgPath,
    job_id: jobId,
    job: last,
  };
}

function wfmOrigins() {
  const explicit = String(process.env.PS5_WFM_ORIGIN || "").trim().replace(/\/+$/, "");
  const list = [];
  if (explicit) list.push(explicit);
  list.push("http://127.0.0.1:8888");
  try {
    const sm = new URL(shadowMountApiOrigin());
    if (sm.hostname && sm.hostname !== "127.0.0.1" && sm.hostname !== "localhost") {
      list.push(`http://${sm.hostname}:8888`);
    }
  } catch {
    /* ignore */
  }
  return [...new Set(list)];
}

/** 通过 WFM :8888 /api/delete 删文件（/mnt/ext1 上 ShadowMount 常因权限拒绝） */
async function deleteViaWfm(paths, timeoutMs = 120000) {
  const targets = (Array.isArray(paths) ? paths : [paths]).map((p) => String(p || "").trim()).filter(Boolean);
  if (!targets.length) return { ok: false, error: "path_empty" };
  const body = new URLSearchParams({ paths: targets.join("\n") }).toString();
  let lastErr = "";
  for (const origin of wfmOrigins()) {
    let url;
    try {
      url = new URL(`${origin}/api/delete`);
    } catch {
      continue;
    }
    const lib = url.protocol === "https:" ? https : http;
    const started = await new Promise((resolve) => {
      const req = lib.request(
        {
          protocol: url.protocol,
          hostname: url.hostname,
          port: url.port || 80,
          path: url.pathname,
          method: "POST",
          headers: {
            "content-type": "application/x-www-form-urlencoded",
            "content-length": Buffer.byteLength(body),
            accept: "application/json",
            connection: "close",
          },
          timeout: 15000,
        },
        (res) => {
          const chunks = [];
          res.on("data", (c) => chunks.push(c));
          res.on("end", () => {
            let data = {};
            try {
              data = JSON.parse(Buffer.concat(chunks).toString("utf8") || "{}");
            } catch {
              data = {};
            }
            resolve({
              ok: !!(data.ok || data.task_id),
              status: res.statusCode || 0,
              data,
              origin,
              error: data.error || "",
            });
          });
        },
      );
      req.on("timeout", () => {
        req.destroy();
        resolve({ ok: false, error: "wfm_timeout", origin });
      });
      req.on("error", (err) => resolve({ ok: false, error: String(err?.message || err), origin }));
      req.write(body);
      req.end();
    });
    if (!started.ok) {
      lastErr = started.error || `wfm_http_${started.status || 0}`;
      continue;
    }
    const deadline = Date.now() + timeoutMs;
    while (Date.now() < deadline) {
      await sleepMs(1000);
      const st = await new Promise((resolve) => {
        let u;
        try {
          u = new URL(`${origin}/api/tasks`);
        } catch {
          resolve({ ok: false });
          return;
        }
        const lib2 = u.protocol === "https:" ? https : http;
        const req = lib2.request(
          {
            protocol: u.protocol,
            hostname: u.hostname,
            port: u.port || 80,
            path: u.pathname,
            method: "GET",
            headers: { accept: "application/json", connection: "close" },
            timeout: 8000,
          },
          (res) => {
            const chunks = [];
            res.on("data", (c) => chunks.push(c));
            res.on("end", () => {
              try {
                resolve({ ok: true, data: JSON.parse(Buffer.concat(chunks).toString("utf8") || "{}") });
              } catch {
                resolve({ ok: false });
              }
            });
          },
        );
        req.on("error", () => resolve({ ok: false }));
        req.on("timeout", () => {
          req.destroy();
          resolve({ ok: false });
        });
        req.end();
      });
      const tasks = st.data?.tasks || [];
      const mine = tasks.find((t) => Number(t.id) === Number(started.data?.task_id));
      if (!mine) {
        // 任务列表空了，视为完成
        return { ok: true, mode: "wfm_delete", origin, paths: targets, task_id: started.data?.task_id };
      }
      if (String(mine.state || "") === "done" || String(mine.state || "") === "failed") {
        return {
          ok: String(mine.state) === "done" && !mine.error,
          mode: "wfm_delete",
          origin,
          paths: targets,
          task: mine,
          error: mine.error || "",
        };
      }
    }
    return { ok: true, mode: "wfm_delete", origin, paths: targets, task_id: started.data?.task_id, note: "timeout_assumed_ok" };
  }
  return { ok: false, error: lastErr || "wfm_unavailable" };
}

/** 删除已安装成功的 PKG 源（SM API → 本机 rm → WFM :8888） */
async function deleteShadowMountSource(pkgPath) {
  const target = String(pkgPath || "").trim();
  if (!target) return { ok: false, error: "path_empty" };
  const parent = path.dirname(target);
  const api = await shadowMountJsonPost("/api/v1/sources/delete", { path: target, confirm: true }, 30000);
  if (api.ok || (api.status > 0 && api.status < 400 && api.data?.job_id)) {
    const deadline = Date.now() + 120000;
    let last = api.data || {};
    while (Date.now() < deadline) {
      if (!last.active) break;
      await sleepMs(1000);
      const st = await shadowMountJsonPost("/api/v1/games/storage/status", {}, 10000);
      if (st.data) last = st.data;
    }
    if (parent && parent !== "/" && /\/PPSA\d{5}-[a-z]$/i.test(parent)) {
      await shadowMountJsonPost("/api/v1/sources/delete", { path: parent, confirm: true }, 30000);
    }
    return { ok: true, mode: "api_delete", path: target, job: last };
  }

  try {
    if (fs.existsSync(target)) fs.rmSync(target, { force: true });
    if (parent && parent !== "/" && fs.existsSync(parent)) {
      const left = fs.readdirSync(parent).filter((n) => n !== "." && n !== ".." && n !== "@eaDir");
      if (left.length === 0) fs.rmSync(parent, { recursive: true, force: true });
    }
    if (!fs.existsSync(target)) return { ok: true, mode: "fs_rm", path: target };
  } catch (err) {
    /* fall through to WFM */
    void err;
  }

  const paths = [target];
  if (parent && parent !== "/" && /\/PPSA\d{5}-[a-z]$/i.test(parent)) paths.push(parent);
  const wfm = await deleteViaWfm(paths);
  if (wfm.ok) return { ...wfm, path: target };
  return {
    ok: false,
    path: target,
    error: wfm.error || api.error || "delete_failed",
    api_error: api.error || "",
  };
}

async function restartShadowMount() {
  const custom = String(process.env.PS5_SHADOWMOUNT_RESTART || "").trim();
  if (custom) {
    // 支持整行 shell，例如：killall ShadowMount; /path/ShadowMount &
    const result = await runCommand("/bin/sh", ["-c", custom], { timeoutMs: 30000 });
    return { attempted: true, ...result, mode: "custom" };
  }

  // 优先：ShadowMountPlus HTTP 扫描（真机插件已在跑时无需找 restart.sh）
  const api = await requestShadowMountScan();
  if (api.ok) {
    return {
      attempted: true,
      ok: true,
      mode: "api_scan",
      origin: api.origin,
      stdout: JSON.stringify(api.data || {}),
      stderr: "",
    };
  }

  const candidates = [
    "/data/homebrew/ShadowMountPlus/restart.sh",
    "/data/homebrew/ShadowMount/restart.sh",
    "/user/data/homebrew/ShadowMountPlus/restart.sh",
    "/user/data/homebrew/ShadowMount/restart.sh",
    "/data/homebrew/ShadowMountPlus/ShadowMountPlus",
    "/data/homebrew/ShadowMount/ShadowMount",
    "/user/data/homebrew/ShadowMountPlus/ShadowMountPlus",
    "/user/data/homebrew/ShadowMount/ShadowMount",
  ];
  for (const bin of candidates) {
    if (!fs.existsSync(bin)) continue;
    if (bin.endsWith(".sh")) {
      const result = await runCommand("/bin/sh", [bin], { timeoutMs: 30000 });
      return { attempted: true, ...result, mode: "script", path: bin };
    }
    // 先停再起（尽力而为）
    await runCommand("killall", ["ShadowMountPlus"], { timeoutMs: 3000 });
    await runCommand("killall", ["ShadowMount"], { timeoutMs: 3000 });
    const result = await runCommand(bin, [], { timeoutMs: 15000 });
    return { attempted: true, ...result, mode: "binary", path: bin };
  }
  return {
    attempted: false,
    ok: false,
    stderr: "shadowmount_not_found",
    api_error: api.error || "",
    hint: "插件若已安装：确认 :10101 可访问，或在 ShadowMountPlus 内手动扫描",
  };
}

/**
 * Pkgmanager 插件（:8844）：POST /api/queue { jobs:[{path,...}] }，再轮询 GET /api/queue。
 */
async function installWithPkgManagerPlugin(filePath, { deleteSource = true, pollMs = 2000, timeoutMs = 7200000 } = {}) {
  const pkgPath = String(filePath || "").trim();
  if (!pkgPath) {
    return { ok: false, error: "pkg_path_empty", mode: "pkgmanager_plugin" };
  }
  const origin = pkgManagerApiOrigin();
  const version = await httpJsonRequest(origin, "/api/version", { timeoutMs: 5000 });
  if (!version.ok) {
    return {
      ok: false,
      error: version.error || "pkgmanager_plugin_unreachable",
      mode: "pkgmanager_plugin",
      origin,
      status: version.status,
    };
  }

  let titleId = "";
  const base = path.basename(pkgPath).replace(/\.pkg$/i, "");
  const m = base.match(/^(PPSA\d{5})/i);
  if (m) titleId = m[1].toUpperCase();

  const enqueue = await httpJsonRequest(origin, "/api/queue", {
    method: "POST",
    payload: {
      jobs: [
        {
          path: pkgPath,
          title_id: titleId,
          title_name: "",
          content_id: "",
          kind: "base",
          version: "",
          total_bytes: 0,
        },
      ],
    },
    timeoutMs: 15000,
  });
  const ids = enqueue.data?.ids || [];
  const jobId = Number(ids[0] || 0);
  if (!enqueue.ok || enqueue.data?.success === false || !jobId) {
    return {
      ok: false,
      error: enqueue.data?.error || enqueue.error || "queue_enqueue_failed",
      mode: "pkgmanager_plugin",
      origin,
      status: enqueue.status,
      data: enqueue.data,
      path: pkgPath,
    };
  }

  const terminalOk = new Set(["completed", "submitted"]);
  const terminalFail = new Set(["failed", "blocked", "canceled", "cancelled", "aborted"]);
  const deadline = Date.now() + timeoutMs;
  let lastJob = { id: jobId, state: "queued", path: pkgPath };
  while (Date.now() < deadline) {
    await sleepMs(pollMs);
    const q = await httpJsonRequest(origin, "/api/queue", { timeoutMs: 10000 });
    const jobs = q.data?.jobs || [];
    const job = jobs.find((j) => Number(j.id) === jobId) || jobs.find((j) => j.path === pkgPath);
    if (job) lastJob = job;
    const state = String(lastJob.state || "").toLowerCase();
    if (terminalOk.has(state)) {
      const result = {
        ok: true,
        mode: "pkgmanager_plugin",
        path: pkgPath,
        job_id: jobId,
        state,
        title_id: lastJob.title_id || titleId,
        title_name: lastJob.title_name || "",
        progress: Number(lastJob.progress || 0),
        origin,
        job: lastJob,
      };
      if (deleteSource) result.cleanup = await deleteShadowMountSource(pkgPath);
      return result;
    }
    if (terminalFail.has(state)) {
      return {
        ok: false,
        error: lastJob.error || `job_${state}`,
        mode: "pkgmanager_plugin",
        path: pkgPath,
        job_id: jobId,
        state,
        origin,
        job: lastJob,
      };
    }
  }
  return {
    ok: false,
    error: "pkgmanager_plugin_timeout",
    mode: "pkgmanager_plugin",
    path: pkgPath,
    job_id: jobId,
    job: lastJob,
    origin,
  };
}

async function installWithPkgManager(filePath, { deleteSource = true } = {}) {
  if (!filePath) {
    return { ok: false, error: "pkg_file_missing", path: "" };
  }

  // 1) 优先 Pkgmanager 插件 :8844
  const viaPlugin = await installWithPkgManagerPlugin(filePath, { deleteSource });
  if (viaPlugin.ok) {
    return {
      ok: true,
      mode: viaPlugin.mode,
      path: filePath,
      title_id: viaPlugin.title_id || "",
      title_name: viaPlugin.title_name || "",
      job_id: viaPlugin.job_id,
      cleanup: viaPlugin.cleanup,
      stdout: "",
      stderr: "",
    };
  }
  if (viaPlugin.job_id && viaPlugin.error && viaPlugin.error !== "pkgmanager_plugin_unreachable") {
    return {
      ok: false,
      error: viaPlugin.error || "pkgmanager_plugin_failed",
      mode: viaPlugin.mode,
      path: filePath,
      job: viaPlugin.job,
      hint: "Pkgmanager 插件安装失败，详见 :8844 队列",
    };
  }

  // 2) 回退 ShadowMountPlus packages/install
  const viaApi = await installWithShadowMountPkg(filePath, { deleteSource });
  if (viaApi.ok) {
    return {
      ok: true,
      mode: viaApi.mode,
      path: filePath,
      title_id: viaApi.title_id || "",
      title_name: viaApi.title_name || "",
      job_id: viaApi.job_id,
      cleanup: viaApi.cleanup,
      stdout: "",
      stderr: "",
      pkgmanager_fallback_from: viaPlugin.error || "",
    };
  }
  const smReachable = Number(viaApi.status || 0) > 0 || viaApi.job_id;
  if (smReachable && viaApi.error && viaApi.error !== "packages_install_failed") {
    return {
      ok: false,
      error: viaApi.error || "shadowmount_install_failed",
      mode: viaApi.mode,
      path: filePath,
      job: viaApi.job,
      hint: "ShadowMountPlus 安装失败，详见插件传输面板",
      pkgmanager_error: viaPlugin.error || "",
    };
  }

  return {
    ok: false,
    error: viaPlugin.error || viaApi.error || "pkg_install_unavailable",
    mode: viaPlugin.error ? viaPlugin.mode : viaApi.mode || "pkgmanager_plugin",
    path: filePath,
    hint: "未连通 Pkgmanager(:8844) 与 ShadowMount+(:10101)，无法安装 PKG",
    pkgmanager_error: viaPlugin.error || "",
    shadowmount_error: viaApi.error || "",
  };
}

async function prepareExfatInstall(item) {
  const dir = exfatDir();
  ensureDir(dir);
  const title = String(item?.title || `game_${item?.game_id || ""}`).slice(0, 80);
  const safeTitle = title.replace(/[<>:"/\\|?*\x00-\x1f]/g, "_").trim() || "game";
  const targetHint = path.join(dir, safeTitle);

  // 重装：清掉 exFAT 上同名旧目录（was_installed 由详情页「重新安装」入口带入）
  let removedOld = null;
  if (item?.was_installed) {
    const candidates = [targetHint];
    // 也按 Title ID 目录名找（安装目录常用 PPSAxxxxx-e 而非标题名）
    for (const id of item?.title_ids || []) {
      candidates.push(path.join(dir, id));
      candidates.push(path.join(dir, `${id}-e`));
      candidates.push(path.join(dir, `${id}-E`));
    }
    removedOld = { matched: 0, removed: 0 };
    for (const cand of candidates) {
      if (!fs.existsSync(cand)) continue;
      if (cand === dir) continue; // 防御：绝不动 exFAT 根目录
      removedOld.matched += 1;
      try {
        fs.rmSync(cand, { recursive: true, force: true });
        removedOld.removed += 1;
      } catch {
        /* 删除失败不中断重装，提示用户手动清 */
      }
    }
  }

  const shadow = await restartShadowMount();
  const reinstallNote = item?.was_installed
    ? removedOld && removedOld.matched > 0
      ? `重装：已清除旧目录 ${removedOld.removed}/${removedOld.matched} 个。`
      : "重装：未找到同名旧目录，将直接放置新目录。"
    : "";
  return {
    ok: true,
    mode: "exfat",
    exfat_dir: dir,
    place_at: targetHint,
    source_file: item?.final_path || item?.source_url || "",
    removed_old: removedOld,
    shadowmount: shadow,
    message: `${reinstallNote}请将 exFAT 游戏目录放到 ${dir}。${
      shadow.mode === "api_scan" && shadow.ok
        ? "已通知 ShadowMountPlus 重新扫描，稍后可在插件中打开游戏"
        : shadow.attempted
          ? shadow.ok
            ? "已尝试重启 ShadowMount（成功）"
            : "已尝试重启 ShadowMount（失败），请在插件中手动扫描"
          : "未检测到 ShadowMountPlus 扫描接口，请在插件中手动刷新后再打开游戏"
    }`,
  };
}

function findAllPkgsInDir(dirPath) {
  /** 递归收集目录内全部 .pkg，按体积降序（主包通常最大，先装）。 */
  const found = [];
  try {
    const stat = fs.statSync(dirPath);
    if (!stat.isDirectory()) return found;
    const walk = (dir) => {
      let entries;
      try {
        entries = fs.readdirSync(dir, { withFileTypes: true });
      } catch {
        return;
      }
      for (const ent of entries) {
        if (ent.name.startsWith(".") || ent.name === "@eaDir" || ent.name === "#recycle") continue;
        const full = path.join(dir, ent.name);
        if (ent.isDirectory()) walk(full);
        else if (ent.isFile() && ent.name.toLowerCase().endsWith(".pkg")) {
          try {
            found.push({ path: full, size: fs.statSync(full).size });
          } catch {
            found.push({ path: full, size: 0 });
          }
        }
      }
    };
    walk(dirPath);
  } catch {
    return [];
  }
  found.sort((a, b) => b.size - a.size);
  return found;
}

function findPkgInDir(dirPath) {
  const all = findAllPkgsInDir(dirPath);
  return all[0]?.path || "";
}

function describePkgInstall(result, filePath) {
  if (result?.ok) {
    const via =
      result.mode === "pkgmanager_plugin"
        ? "Pkgmanager(:8844)"
        : result.mode === "shadowmount_packages"
          ? "ShadowMount+"
          : "PKG 安装器";
    const cleaned = result.cleanup?.ok ? "；已删除下载 PKG 释放空间" : "";
    return `已通过 ${via} 安装：${filePath}${cleaned}`;
  }
  return `PKG 安装失败：${result?.error || result?.hint || "unknown"}`;
}

/**
 * 下载完成后按落盘结果决定安装任务：
 * - 目录里有任意 .pkg → 全部逐个交给 ShadowMount+/PKGMANAGER（大包优先）
 * - 否则按 exFAT/目录游戏 → 重启 ShadowMount
 * @returns {{ mode: string, ok: boolean, message: string, ... }}
 */
async function finalizePs5Install(item) {
  const format = normalizeFormat(item?.package_format || item?.format || "");
  const finalPath = String(item?.final_path || "");
  if (!finalPath) {
    return { mode: format || "copy", ok: false, message: "缺少 final_path，无法安装" };
  }

  // PC 调试链路：PKG 安装依赖 PS5 本机插件（Pkgmanager/ShadowMount），PC 只负责下载落盘
  if (isPcRuntime()) {
    return {
      mode: "pc_saved",
      ok: true,
      skipped: true,
      message: `PC 模式：文件已保存到 ${finalPath}。安装请在 PS5 客户端进行。`,
    };
  }

  let scanRoot = finalPath;
  let finalIsDir = false;
  try {
    const st = fs.statSync(finalPath);
    finalIsDir = st.isDirectory();
    if (!finalIsDir && finalPath.toLowerCase().endsWith(".pkg")) {
      const result = await installWithPkgManager(finalPath, { deleteSource: true });
      return {
        mode: format || "pkg",
        ok: result.ok,
        pkgs: [finalPath],
        message: describePkgInstall(result, finalPath),
        ...result,
      };
    }
    if (!finalIsDir) scanRoot = path.dirname(finalPath);
  } catch {
    return { mode: format || "copy", ok: false, message: `落盘路径不存在：${finalPath}` };
  }

  const pkgs = findAllPkgsInDir(scanRoot);
  if (pkgs.length > 0) {
    const results = [];
    for (const pkg of pkgs) {
      results.push({ path: pkg.path, ...(await installWithPkgManager(pkg.path, { deleteSource: true })) });
    }
    /* 体积最大的视为本体；其余为补丁/DLC/插件。本体成功即算安装成功。 */
    const main = results[0];
    const addons = results.slice(1);
    const mainOk = !!main?.ok;
    const addonFails = addons.filter((r) => !r.ok);
    const okN = results.filter((r) => r.ok).length;
    const cleanedN = results.filter((r) => r.cleanup?.ok).length;
    const mode = format && isPkgLike(format) ? format : "fpkg";
    const modes = results.map((r) => r.mode);
    const via = modes.includes("pkgmanager_plugin")
      ? "Pkgmanager(:8844)"
      : modes.includes("shadowmount_packages")
        ? "ShadowMount+"
        : "PKG 安装器";
    const addonFailPaths = addonFails.map((r) => r.path).filter(Boolean);
    const addonFailReason = addonFails
      .map((r) => {
        const leaf = path.basename(r.path || "") || r.path || "pkg";
        return `${leaf}：${r.error || r.hint || "安装失败"}`;
      })
      .join("；")
      .slice(0, 480);
    let message = "";
    if (mainOk && addonFails.length === 0) {
      message =
        results.length === 1
          ? `本体已安装成功：${scanRoot}`
          : `本体与全部附加内容已安装（${results.length} 个 PKG）：${scanRoot}${
              cleanedN ? `；已清理 ${cleanedN} 个源文件` : ""
            }`;
    } else if (mainOk) {
      message = `本体已安装成功；DLC/插件有 ${addonFails.length} 个未装上`;
    } else {
      message = `本体 PKG 安装失败：${main?.error || main?.hint || describePkgInstall(main, main?.path || scanRoot)}`;
    }
    return {
      mode,
      ok: mainOk,
      pkgs: results.map((r) => r.path),
      installed: okN,
      total_pkgs: results.length,
      cleaned: cleanedN,
      via,
      addon_fail_reason: mainOk && addonFailReason ? addonFailReason : "",
      addon_fail_paths: mainOk && addonFailPaths.length ? addonFailPaths.join("|") : "",
      message,
      results,
    };
  }

  /* 无 .pkg：镜像可提升到盘根；文件夹游戏（eboot+sce_sys）必须整目录留在子文件夹 */
  let placeAt = scanRoot;
  let promoteNote = "";
  const folderGame = isFolderGameDir(scanRoot) || isFolderGameDir(finalPath);
  if (!folderGame && (finalIsDir || isExfat(format))) {
    const diskRoot = isExfat(format) ? exfatDir() : path.dirname(scanRoot);
    const promoted = promoteImagesToDiskRoot(scanRoot, diskRoot);
    if (promoted.moved && promoted.imagePath) {
      placeAt = promoted.imagePath;
      promoteNote = `exFAT 镜像已迁移到盘根：${promoted.imagePath}。`;
    }
  }
  if (folderGame) {
    placeAt = finalIsDir ? finalPath : scanRoot;
    promoteNote = `文件夹游戏已就位：${placeAt}。`;
  }
  const shadow = await restartShadowMount();
  return {
    mode: folderGame ? "folder" : "exfat",
    ok: true,
    content_layout: folderGame ? "folder" : "image",
    exfat_dir: isExfat(format) ? exfatDir() : placeAt,
    place_at: placeAt,
    shadowmount: shadow,
    message: `${promoteNote}${
      shadow.mode === "api_scan" && shadow.ok
        ? "已通知 ShadowMountPlus 重新扫描，稍后可在插件中打开游戏"
        : shadow.attempted
          ? shadow.ok
            ? "已尝试重启 ShadowMount（成功）"
            : "已尝试重启 ShadowMount（失败），请在插件中手动扫描"
          : "未检测到 ShadowMountPlus 扫描接口，请在插件中手动刷新后再打开游戏"
    }`,
  };
}

/**
 * 重试任务里记录的失败附加 PKG（DLC/插件）。要求本体已 install_ok。
 */
async function reinstallFailedAddons(item) {
  const paths = String(item?.addon_fail_paths || "")
    .split("|")
    .map((p) => p.trim())
    .filter(Boolean);
  if (!paths.length) {
    return {
      ok: false,
      error: "no_addon_failures",
      tried: 0,
      installed: 0,
      remaining: 0,
      message: "没有可重试的附加 PKG",
      addon_fail_reason: "",
      addon_fail_paths: "",
    };
  }
  const still = [];
  let installed = 0;
  for (const pkgPath of paths) {
    let result;
    if (!fs.existsSync(pkgPath)) {
      result = { ok: false, error: "源 PKG 已不存在", path: pkgPath };
    } else {
      result = await installWithPkgManager(pkgPath, { deleteSource: true });
      result.path = pkgPath;
    }
    if (result.ok) installed += 1;
    else still.push(result);
  }
  const addonFailPaths = still.map((r) => r.path).filter(Boolean);
  const addonFailReason = still
    .map((r) => {
      const leaf = path.basename(r.path || "") || r.path || "pkg";
      return `${leaf}：${r.error || r.hint || "安装失败"}`;
    })
    .join("；")
    .slice(0, 480);
  const remaining = still.length;
  const message =
    remaining === 0
      ? `本体已安装成功；附加内容已全部重装（${installed}）`
      : `本体已安装成功；DLC/插件仍有 ${remaining} 个未装上`;
  return {
    ok: true,
    tried: paths.length,
    installed,
    remaining,
    message,
    addon_fail_reason: remaining ? addonFailReason : "",
    addon_fail_paths: remaining ? addonFailPaths.join("|") : "",
  };
}

export {
  finalizePs5Install,
  reinstallFailedAddons,
  normalizeFormat,
  isPkgLike,
  isExfat,
  isImageContainerName,
  isFolderGameDir,
  detectContentLayoutFromFiles,
  promoteImagesToDiskRoot,
  exfatDir,
  isPcRuntime,
  resolvePkgManager,
  findPkgInDir,
  findAllPkgsInDir,
};
