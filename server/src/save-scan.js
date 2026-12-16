/**
 * 扫描本机存档目录，提取 PS Title ID（对齐 Garlic SaveMgr / 系统路径）。
 *
 * 默认根（真机）：
 *   /user/home/<uid>/savedata_prospero/<TITLE>
 *   /user/home/<uid>/savedata/<TITLE>
 *   /data/garlic/backups/<TITLE>…（备份目录名或 zip 前缀）
 *
 * 开发可用环境变量：
 *   GAMEFUN_SAVE_ROOTS=/path1:/path2
 *   或在 data/mock-saves/ 下放 Title 目录做联调
 */
import fs from "node:fs";
import path from "node:path";
import { fileURLToPath } from "node:url";

const TITLE_RE = /^(CUSA|PPSA|NPWR|CUS[A-Z])[0-9A-Z]{4,20}$/i;
const currentDir = path.dirname(fileURLToPath(import.meta.url));
const dataDir = path.resolve(currentDir, "../data");

function normalizeTitle(name) {
  const base = String(name || "")
    .replace(/\.(zip|tar|gz|7z)$/i, "")
    .split(/[_\-.]/)[0]
    .trim()
    .toUpperCase();
  if (!TITLE_RE.test(base)) return "";
  return base.slice(0, 32);
}

function pushTitle(map, titleId, mtimeMs) {
  if (!titleId) return;
  const prev = map.get(titleId);
  const ts = Number.isFinite(mtimeMs) ? mtimeMs : Date.now();
  if (!prev || ts > prev) map.set(titleId, ts);
}

function walkTitles(root, map, depth = 0) {
  if (!root || depth > 4) return;
  let entries;
  try {
    entries = fs.readdirSync(root, { withFileTypes: true });
  } catch {
    return;
  }
  for (const ent of entries) {
    const name = ent.name;
    if (name === "." || name === ".." || name.startsWith(".")) continue;
    const full = path.join(root, name);
    let st;
    try {
      st = fs.statSync(full);
    } catch {
      continue;
    }
    const title = normalizeTitle(name);
    if (title) {
      pushTitle(map, title, st.mtimeMs);
      continue;
    }
    if (ent.isDirectory() && depth < 3) {
      walkTitles(full, map, depth + 1);
    }
  }
}

function defaultRoots() {
  const roots = [];
  const env = String(process.env.GAMEFUN_SAVE_ROOTS || "").trim();
  if (env) {
    for (const part of env.split(/[:;]/)) {
      const p = part.trim();
      if (p) roots.push(p);
    }
  }
  // Garlic / 系统存档（真机）
  roots.push("/user/home");
  roots.push("/data/garlic/backups");
  roots.push("/mnt/usb0/garlic-backups");
  roots.push("/mnt/usb0/PS5/SAVEDATA");
  // 开发 mock
  roots.push(path.join(dataDir, "mock-saves"));
  return roots;
}

/**
 * @returns {{ titles: Array<{title_id:string,last_seen_at:string}>, roots_scanned: string[], error?: string }}
 */
export function scanSaveTitles() {
  const map = new Map();
  const scanned = [];
  for (const root of defaultRoots()) {
    if (!fs.existsSync(root)) continue;
    scanned.push(root);
    try {
      const st = fs.statSync(root);
      if (!st.isDirectory()) continue;
      // /user/home/<uid>/savedata(_prospero)
      if (path.basename(root) === "home" || root.endsWith(`${path.sep}home`)) {
        let users;
        try {
          users = fs.readdirSync(root, { withFileTypes: true });
        } catch {
          continue;
        }
        for (const u of users) {
          if (!u.isDirectory()) continue;
          for (const sub of ["savedata_prospero", "savedata"]) {
            walkTitles(path.join(root, u.name, sub), map, 0);
          }
        }
      } else {
        walkTitles(root, map, 0);
      }
    } catch {
      /* 无权限等忽略 */
    }
  }
  const titles = [...map.entries()]
    .sort((a, b) => b[1] - a[1])
    .map(([title_id, ms]) => ({
      title_id,
      last_seen_at: new Date(ms).toISOString(),
    }));
  return { titles, roots_scanned: scanned };
}
