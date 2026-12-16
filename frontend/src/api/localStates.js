/**
 * 本机三态（已安装 / 下载中 / 暂停）数据源：
 * - installed/check 的底层扫描：GET /api/client/installed → title_ids
 * - 本机下载队列：GET /api/client/downloads → items
 * 列表页（Home / Favorites / Wishlists）共用，带 TTL 缓存避免重复扫描。
 */
import { request } from "./http.js";

/** Title ID 提取：与边车 local-installed.js 同规则（PPSA/CUSA/NPWR…） */
const TITLE_ID_RE = /\b((?:PPSA|CUSA|NPWR)\d{4,6})(?:-[a-z])?\b/gi;

export function productCodeTitleIds(code) {
  const text = String(code || "").replace(/[/\\,，\s]+/g, " ");
  if (!text) return [];
  const out = new Set();
  let m;
  const re = new RegExp(TITLE_ID_RE.source, "gi");
  while ((m = re.exec(text)) !== null) out.add(m[1].toUpperCase());
  return [...out];
}

export function downloadPct(item) {
  const done = Number(item?.bytes_done) || 0;
  const total =
    Number(item?.bytes_total) ||
    (Number(item?.size_mb) > 0 ? Math.round(Number(item?.size_mb) * 1024 * 1024) : 0);
  if (total > 0 && done >= 0) return Math.min(100, Math.round((100 * done) / total));
  const p = Number(item?.progress);
  return Number.isFinite(p) ? Math.min(100, Math.max(0, Math.round(p))) : 0;
}

/** 队列项状态 → 卡片三态 */
export function queueStateOf(item) {
  const status = String(item?.status || "");
  const downloading = ["queued", "downloading", "waiting_channel"].includes(status);
  const paused = status === "paused";
  return {
    downloading,
    paused,
    queued: status === "queued" || status === "waiting_channel",
    pct: downloadPct(item),
  };
}

/** 一次请求的 TTL 缓存：翻页/筛选/切页面时复用 */
const cache = { at: 0, installedIds: null, queueMap: null };
const TTL = 60_000;

export async function fetchLocalStates(force = false) {
  const now = Date.now();
  if (!force && cache.installedIds && now - cache.at < TTL) return cache;
  const [installedRes, downloadsRes] = await Promise.all([
    request("/api/client/installed", { silent: true }).catch(() => null),
    request("/api/client/downloads", { silent: true }).catch(() => null),
  ]);
  const installedIds = new Set(
    (installedRes?.title_ids || []).map((t) => String(t).toUpperCase()),
  );
  const queueMap = new Map();
  for (const item of downloadsRes?.items || []) {
    const gid = Number(item.game_id) || 0;
    if (!gid) continue;
    queueMap.set(gid, queueStateOf(item));
  }
  cache.installedIds = installedIds;
  cache.queueMap = queueMap;
  cache.at = now;
  return cache;
}

/**
 * 把三态合并进游戏列表（就地 patch，列表不重建）。
 * 返回是否发生变化。失败静默（不打断浏览）。
 */
export async function mergeLocalStates(gamesRef, { force = false } = {}) {
  const list = gamesRef.value;
  if (!Array.isArray(list) || !list.length) return false;
  let states;
  try {
    states = await fetchLocalStates(force);
  } catch {
    return false;
  }
  const { installedIds, queueMap } = states;
  let changed = false;
  const next = list.map((g) => {
    const ids = productCodeTitleIds(g.product_code);
    const installed = ids.length > 0 && ids.some((id) => installedIds.has(id));
    const q = queueMap.get(Number(g.id));
    const downloading = !!q?.downloading;
    const paused = !!q?.paused;
    if (
      g.local_installed === installed &&
      g.local_downloading === downloading &&
      g.local_paused === paused &&
      g.local_download_pct === (q?.pct || 0) &&
      g.local_queued === !!q?.queued
    ) {
      return g;
    }
    changed = true;
    return {
      ...g,
      local_installed: installed,
      local_downloading: downloading,
      local_paused: paused,
      local_queued: !!q?.queued,
      local_download_pct: q?.pct || 0,
    };
  });
  if (changed) gamesRef.value = next;
  return changed;
}
