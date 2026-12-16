<script setup>
import { computed, onMounted, onUnmounted, ref } from "vue";
import { request } from "../api/http.js";
import SmartImage from "../components/SmartImage.vue";
import {
  formatBytesShort,
  formatEta,
  formatSpeed,
  hasAddonInstallFailure,
  isCancellableDownload,
  isClearableDownload,
  statusLabelForItem,
} from "../api/storage.js";

const loading = ref(true);
const error = ref("");
const items = ref([]);
const removingId = ref("");
const cancellingId = ref("");
const resumingId = ref("");
const pausingId = ref("");
const reinstallingId = ref("");
const clearing = ref(false);
const tempSuffix = ref(".gamefun");
let timer = null;

/** @type {Map<string, { t: number, bytes: number, speed: number, ema: number }>} */
const speedSamples = new Map();

const clearableCount = computed(() => items.value.filter((item) => isClearableDownload(item)).length);

/* ── 顶部统计（网盘式概览） ── */
const activeItems = computed(() => items.value.filter((it) => it.status === "downloading"));
const queuedCount = computed(
  () => items.value.filter((it) => ["queued", "waiting_channel"].includes(it.status)).length,
);
const pausedCount = computed(() => items.value.filter((it) => it.status === "paused").length);
const failedCount = computed(() => items.value.filter((it) => it.status === "failed").length);
const doneCount = computed(() => items.value.filter((it) => it.status === "done").length);
const totalSpeed = computed(() =>
  activeItems.value.reduce((sum, it) => sum + (Number(it._speed_bps) || 0), 0),
);
const totalSpeedText = computed(() => formatSpeed(totalSpeed.value) || "");

/* 速度历史 → 迷你波形图（最近 40 个采样点） */
const speedHistory = ref([]);
const HISTORY_LEN = 40;
const sparkPoints = computed(() => {
  const hist = speedHistory.value;
  if (hist.length < 2) return "";
  const max = Math.max(...hist, 1);
  const step = 100 / (HISTORY_LEN - 1);
  const offset = HISTORY_LEN - hist.length;
  return hist
    .map((v, i) => `${((i + offset) * step).toFixed(2)},${(26 - (v / max) * 22).toFixed(2)}`)
    .join(" ");
});
const sparkArea = computed(() =>
  sparkPoints.value ? `${sparkPoints.value} 100,28 0,28` : "",
);

/* ── 环形进度（封面外圈） ── */
const RING_R = 31;
const RING_C = 2 * Math.PI * RING_R;
function ringOffset(item) {
  const p = Math.min(100, Math.max(0, progressOf(item)));
  return (RING_C * (1 - p / 100)).toFixed(2);
}

/* ── 状态视觉映射 ── */
function visualState(item) {
  if (hasAddonInstallFailure(item)) return "addon_pending";
  return item.status || "queued";
}
function stateClass(item) {
  const s = visualState(item);
  if (s === "downloading") return "is-active";
  if (s === "done") return "is-done";
  if (s === "failed") return "is-failed";
  if (s === "addon_pending") return "is-warn";
  return "is-idle";
}

/* 速度箭头活跃度：按速率分档，越快箭头闪动越急 */
function speedTier(item) {
  const mbps = (Number(item._speed_bps) || 0) / (1024 * 1024);
  if (mbps >= 8) return "fast";
  if (mbps >= 1) return "mid";
  return "slow";
}

function formatChip(item) {
  const raw = String(item?.package_format || "").trim().toUpperCase();
  if (!raw) return "";
  if (raw.includes("FPKG") || raw.includes("FAKE")) return "FPKG";
  if (raw.includes("PKG")) return "PKG";
  if (raw.includes("EXFAT") || raw.includes("EX-FAT")) return "exFAT";
  return raw.slice(0, 8);
}

function targetChip(item) {
  return String(item?.target_label || "").trim();
}

function bytesTotalOf(item) {
  const total = Number(item?.bytes_total) || 0;
  if (total > 0) return total;
  const mb = Number(item?.size_mb) || 0;
  return mb > 0 ? Math.round(mb * 1024 * 1024) : 0;
}

function progressOf(item) {
  if (Number.isFinite(Number(item?._progress))) {
    return Math.min(100, Math.max(0, Number(item._progress)));
  }
  const done = Number(item?.bytes_done) || 0;
  const total = bytesTotalOf(item);
  if (total > 0 && done >= 0) return Math.min(100, Math.max(0, (100 * done) / total));
  const value = Number(item?.progress);
  if (Number.isFinite(value) && value > 0) return Math.min(100, Math.max(0, value));
  return 0;
}

function progressText(item) {
  const p = progressOf(item);
  if (item.status === "downloading" && p > 0 && p < 100) return `${p.toFixed(1)}%`;
  return `${Math.round(p)}%`;
}

/** 从 source_url / title 猜落库文件名（与 server buildPaths 对齐） */
function guessFileName(item) {
  const src = String(item?.source_url || "").trim();
  if (src) {
    try {
      const pathPart = src.includes("://") ? new URL(src).pathname : src.replace(/\\/g, "/");
      const base = pathPart.split("/").filter(Boolean).pop() || "";
      if (base) return base;
    } catch {
      /* ignore */
    }
  }
  const title = String(item?.title || "game")
    .replace(/[\\/:*?"<>|]+/g, "_")
    .trim()
    .slice(0, 80);
  return `${title || "game"}.bin`;
}

function joinFsPath(dir, name) {
  const d = String(dir || "").replace(/[/\\]+$/, "");
  if (!d) return name;
  return `${d}/${name}`;
}

/** 最终落库地址：优先完整文件路径，缺省时用目录 + 文件名补全 */
function pathLabel(item) {
  if (item.status === "done" && item.final_path) return item.final_path;
  if (item.final_path) return item.final_path;
  if (item.temp_path) return item.temp_path;
  const dir = String(item.install_path || "").trim();
  if (dir) return joinFsPath(dir, guessFileName(item));
  return item.target_label || "—";
}

/** 常见失败码 → 可读提示（原始码保留在括号里方便排查） */
function errorText(raw) {
  const code = String(raw || "");
  const known = {
    local_file_not_found: "NAS 路径在本机不可达，且内容通道未取到（点「继续」重试）",
    download_not_configured: "还没有可下载的资源地址",
    download_restricted: "账号下载受限，请联系管理员",
    local_dir_empty: "NAS 目录是空的",
    content_manifest_empty: "内容清单为空，NAS 目录可能未就绪",
  };
  if (known[code]) return `${known[code]}（${code}）`;
  if (code.startsWith("content_manifest_http_")) return `内容清单获取失败（${code}）`;
  if (code.startsWith("content_file_http_")) return `内容文件流失败（${code}）`;
  if (code.startsWith("http_")) return `资源服务器返回错误（${code}）`;
  return code;
}

function canPause(item) {
  return ["downloading", "queued"].includes(item.status);
}

function canResume(item) {
  return ["paused", "failed", "waiting_channel"].includes(item.status);
}

function canStart(item) {
  return item.status === "queued";
}

function sizeLine(item) {
  const done = Number(item.bytes_done) || 0;
  const total = bytesTotalOf(item);
  if (total > 0) {
    return `${formatBytesShort(done)} / ${formatBytesShort(total)}`;
  }
  if (done > 0) return `已下 ${formatBytesShort(done)}`;
  if (item.size_mb) return `约 ${formatBytesShort(Number(item.size_mb) * 1024 * 1024)}`;
  return "";
}

function remainLine(item) {
  const done = Number(item.bytes_done) || 0;
  const total = bytesTotalOf(item);
  if (!(total > 0) || done >= total) return "";
  return `还剩 ${formatBytesShort(total - done)}`;
}

/**
 * 速度：优先用最近一次轮询的字节差；再用 EMA 平滑；最后才用服务端 speed_bps。
 * 边车旧逻辑常把 speed_bps 写成 0，前端必须自己算。
 */
function measureSpeed(item, now = Date.now()) {
  const id = String(item?.id || "");
  const done = Number(item?.bytes_done) || 0;
  const serverSpeed = Number(item?.speed_bps) || 0;
  if (!id) return serverSpeed > 0 ? serverSpeed : 0;

  const prev = speedSamples.get(id);
  let instant = 0;
  if (prev && now > prev.t) {
    const dt = (now - prev.t) / 1000;
    const db = done - prev.bytes;
    if (dt >= 0.35 && db >= 0) instant = db / dt;
  }

  let ema = prev?.ema || 0;
  if (instant > 512) {
    ema = ema > 512 ? ema * 0.65 + instant * 0.35 : instant;
  } else if (prev?.speed > 512) {
    ema = prev.ema || prev.speed;
  } else if (serverSpeed > 512) {
    ema = serverSpeed;
  }

  // 展示用：最新瞬时为主，没有则用 EMA / 服务端
  const display = instant > 512 ? instant : ema > 512 ? ema : serverSpeed;
  speedSamples.set(id, {
    t: now,
    bytes: done,
    speed: display > 0 ? display : prev?.speed || 0,
    ema: ema > 0 ? ema : prev?.ema || 0,
  });
  return display;
}

function enrichItem(item, now) {
  const total = bytesTotalOf(item);
  const done = Number(item.bytes_done) || 0;
  const speed =
    item.status === "downloading" || item.status === "paused" ? measureSpeed(item, now) : 0;
  const progress =
    total > 0 ? Math.min(100, Math.max(0, (100 * done) / total)) : Number(item.progress) || 0;

  // ETA 用平滑速度，避免瞬时抖动
  const sample = speedSamples.get(String(item.id || ""));
  const etaSpeed = sample?.ema > 512 ? sample.ema : speed;
  let eta = 0;
  if (item.status === "downloading" && total > done && etaSpeed > 512) {
    eta = (total - done) / etaSpeed;
  }

  return {
    ...item,
    _progress: progress,
    _speed_bps: speed,
    _eta_seconds: eta,
  };
}

function speedLine(item) {
  if (item.status !== "downloading") return "";
  const text = formatSpeed(item._speed_bps);
  return text || (progressOf(item) > 0 ? "测算速度中…" : "");
}

function etaLine(item) {
  if (item.status !== "downloading") return "";
  if (item._eta_seconds > 0) return formatEta(item._eta_seconds);
  if (!(bytesTotalOf(item) > 0)) return "等待总大小…";
  if (!(Number(item._speed_bps) > 512)) return "测算速度中…";
  return "";
}

function applyQueuePayload(data) {
  if (!data || !Array.isArray(data.items)) {
    throw new Error("invalid_queue");
  }
  const now = Date.now();
  const next = data.items.map((item) => enrichItem(item, now));
  const alive = new Set(next.map((it) => String(it.id)));
  for (const key of speedSamples.keys()) {
    if (!alive.has(key)) speedSamples.delete(key);
  }
  items.value = next;
  if (data.temp_suffix) tempSuffix.value = data.temp_suffix;

  // 汇总速度进历史（无活动时缓慢归零，波形自然回落）
  const sum = next.reduce(
    (acc, it) => acc + (it.status === "downloading" ? Number(it._speed_bps) || 0 : 0),
    0,
  );
  const hist = speedHistory.value;
  const last = hist[hist.length - 1] || 0;
  hist.push(sum > 0 ? sum : last * 0.72);
  if (hist.length > HISTORY_LEN) hist.splice(0, hist.length - HISTORY_LEN);
}

async function pauseItem(item) {
  pausingId.value = item.id;
  try {
    await request(`/api/client/downloads/${item.id}/pause`, { method: "POST" });
    await load({ silent: true });
  } catch {
    error.value = "暂停失败";
  } finally {
    pausingId.value = "";
  }
}

async function load({ silent = false } = {}) {
  if (!silent) loading.value = true;
  if (!silent) error.value = "";
  try {
    const data = await request("/api/client/downloads", { silent });
    applyQueuePayload(data);
    if (!silent) error.value = "";
  } catch {
    if (!silent) {
      error.value = "下载队列暂时读不到";
      // 首次失败才清空；静默轮询失败保留上一屏，避免图标有数、列表被刷空
      if (!items.value.length) items.value = [];
    }
  } finally {
    if (!silent) loading.value = false;
  }
}

async function removeItem(item) {
  if (!isClearableDownload(item)) {
    error.value = "只能清除已下载并安装完成的任务";
    return;
  }
  removingId.value = item.id;
  try {
    const data = await request(`/api/client/downloads/${item.id}`, { method: "DELETE" });
    applyQueuePayload(data);
    speedSamples.delete(String(item.id));
    error.value = "";
  } catch (err) {
    error.value =
      err?.payload?.error === "not_clearable" ? "只能清除已下载并安装完成的任务" : "清除失败";
  } finally {
    removingId.value = "";
  }
}

async function cancelItem(item) {
  if (!isCancellableDownload(item) || cancellingId.value) return;
  const id = String(item.id);
  cancellingId.value = id;
  // 乐观更新：先从列表拿掉，避免大包清理/边车忙时看起来「取消不了」
  const prev = items.value.slice();
  items.value = items.value.filter((row) => String(row.id) !== id);
  speedSamples.delete(id);
  try {
    const data = await request(`/api/client/downloads/${id}/cancel`, {
      method: "POST",
      timeoutMs: 60000,
    });
    if (data && Array.isArray(data.items)) {
      applyQueuePayload(data);
    } else {
      // 旧边车可能只回 {ok:true}：再拉一次队列确认
      await load({ silent: true });
      if (items.value.some((row) => String(row.id) === id)) {
        items.value = prev;
        error.value = "取消失败：请重新编译并加载边车后再试";
        return;
      }
    }
    error.value = "";
  } catch (err) {
    const code = err?.payload?.error || "";
    if (code === "not_cancellable") {
      items.value = prev;
      error.value = "已完成的任务请用「清除」";
    } else if (code === "queue_item_not_found") {
      await load({ silent: true });
      error.value = "";
    } else {
      // 超时也可能已取消成功，以队列为准
      await load({ silent: true });
      if (items.value.some((row) => String(row.id) === id)) {
        items.value = prev;
        error.value = "取消下载失败";
      } else {
        error.value = "";
      }
    }
  } finally {
    cancellingId.value = "";
  }
}

async function clearFinished() {
  if (!clearableCount.value || clearing.value) return;
  clearing.value = true;
  try {
    const data = await request("/api/client/downloads/clear-finished", { method: "POST" });
    applyQueuePayload(data);
    error.value = "";
  } catch {
    error.value = "清除失败";
  } finally {
    clearing.value = false;
  }
}

async function resumeItem(item) {
  resumingId.value = item.id;
  try {
    // 先踢醒下载泵（解开边车卡住的 busy），再入队续跑
    try {
      await request("/api/client/downloads/kick", { method: "POST", silent: true });
    } catch {
      /* 旧边车无 kick 时忽略 */
    }
    await request(`/api/client/downloads/${item.id}/resume`, { method: "POST" });
    await load({ silent: true });
  } catch (err) {
    error.value =
      err?.payload?.error === "download_not_configured" ? "还没有可下载的资源地址" : "重新开始失败";
  } finally {
    resumingId.value = "";
  }
}

async function startQueued(item) {
  resumingId.value = item.id;
  try {
    try {
      await request("/api/client/downloads/kick", { method: "POST", silent: true });
    } catch {
      /* ignore */
    }
    await request(`/api/client/downloads/${item.id}/resume`, { method: "POST" });
    await load({ silent: true });
  } catch {
    error.value = "无法开始下载，请重启 PS5 后加载新边车";
  } finally {
    resumingId.value = "";
  }
}

async function reinstallAddons(item) {
  if (!hasAddonInstallFailure(item) || reinstallingId.value) return;
  reinstallingId.value = item.id;
  try {
    await request(`/api/client/downloads/${item.id}/reinstall-addons`, { method: "POST" });
    await load({ silent: true });
    error.value = "";
  } catch (err) {
    const code = err?.payload?.error || "";
    if (code === "download_busy") error.value = "下载/安装正忙，稍后再重装附加内容";
    else if (code === "no_addon_failures") error.value = "没有可重试的附加 PKG";
    else if (code === "addons_reinstall_requires_main_ok") error.value = "需要本体已安装成功才能重装附加内容";
    else error.value = "附加内容重装失败";
  } finally {
    reinstallingId.value = "";
  }
}

onMounted(() => {
  load();
  // 1s 轮询：用相邻两次字节差测算速度与剩余时间
  timer = window.setInterval(() => load({ silent: true }), 1000);
});
onUnmounted(() => {
  if (timer) window.clearInterval(timer);
});
</script>

<template>
  <section class="page inbox-page dl-page">
    <div class="inbox-head dl-head">
      <div>
        <h1 class="store-heading dl-title">
          下载队列
          <span v-if="items.length" class="dl-count">{{ items.length }}</span>
        </h1>
        <p class="inbox-sub">
          临时文件后缀 {{ tempSuffix }} · 大文件默认 8 通道并行 · 取消会清理临时文件
        </p>
      </div>
      <div class="inbox-head-actions">
        <button
          v-if="clearableCount > 0"
          type="button"
          class="dl-btn ghost"
          :disabled="clearing"
          @click="clearFinished"
        >
          <svg viewBox="0 0 24 24" class="dl-ico"><path d="M5 7h14M10 7V5h4v2m-7 0 1 12h8l1-12" fill="none" stroke="currentColor" stroke-width="1.7" stroke-linecap="round" stroke-linejoin="round"/></svg>
          {{ clearing ? "清除中…" : `清除已完成 ${clearableCount}` }}
        </button>
        <button type="button" class="dl-btn ghost" :class="{ spinning: loading }" @click="load()">
          <svg viewBox="0 0 24 24" class="dl-ico"><path d="M20 12a8 8 0 1 1-2.34-5.66M20 4v4h-4" fill="none" stroke="currentColor" stroke-width="1.7" stroke-linecap="round" stroke-linejoin="round"/></svg>
          刷新
        </button>
      </div>
    </div>

    <!-- 概览条：总速度 + 波形 + 状态统计（网盘风格） -->
    <div v-if="items.length" class="dl-overview" :class="{ live: activeItems.length > 0 }">
      <div class="dl-speed-block">
        <span class="dl-speed-label">
          <span class="dl-live-dot" aria-hidden="true" />
          {{ activeItems.length ? "正在下载" : "当前无下载" }}
        </span>
        <span class="dl-speed-value">
          <template v-if="totalSpeedText">
            <svg viewBox="0 0 24 24" class="dl-speed-arrow" aria-hidden="true"><path d="M12 4v13m0 0 5-5m-5 5-5-5" fill="none" stroke="currentColor" stroke-width="2.2" stroke-linecap="round" stroke-linejoin="round"/></svg>
            {{ totalSpeedText }}
          </template>
          <template v-else>—</template>
        </span>
      </div>
      <svg class="dl-spark" viewBox="0 0 100 28" preserveAspectRatio="none" aria-hidden="true">
        <defs>
          <linearGradient id="dlSparkFill" x1="0" y1="0" x2="0" y2="1">
            <stop offset="0%" stop-color="rgba(64,156,255,0.35)" />
            <stop offset="100%" stop-color="rgba(64,156,255,0)" />
          </linearGradient>
        </defs>
        <polygon v-if="sparkArea" :points="sparkArea" fill="url(#dlSparkFill)" />
        <polyline v-if="sparkPoints" :points="sparkPoints" fill="none" stroke="#57b3ff" stroke-width="1.4" stroke-linejoin="round" stroke-linecap="round" vector-effect="non-scaling-stroke" />
      </svg>
      <div class="dl-stats">
        <span v-if="activeItems.length" class="dl-stat" data-kind="active"><i>{{ activeItems.length }}</i>下载中</span>
        <span v-if="queuedCount" class="dl-stat" data-kind="queued"><i>{{ queuedCount }}</i>排队</span>
        <span v-if="pausedCount" class="dl-stat" data-kind="paused"><i>{{ pausedCount }}</i>暂停</span>
        <span v-if="failedCount" class="dl-stat" data-kind="failed"><i>{{ failedCount }}</i>失败</span>
        <span v-if="doneCount" class="dl-stat" data-kind="done"><i>{{ doneCount }}</i>完成</span>
      </div>
    </div>

    <p v-if="loading && !items.length" class="store-msg">正在读取队列…</p>
    <p v-if="error" class="store-msg dl-error-msg">{{ error }}</p>

    <!-- 空状态 -->
    <div v-if="!loading && !error && !items.length" class="dl-empty">
      <div class="dl-empty-art" aria-hidden="true">
        <svg viewBox="0 0 96 96">
          <circle cx="48" cy="48" r="40" fill="none" stroke="rgba(255,255,255,0.08)" stroke-width="2" />
          <circle cx="48" cy="48" r="40" fill="none" stroke="rgba(87,179,255,0.5)" stroke-width="2" stroke-dasharray="60 192" stroke-linecap="round" class="dl-empty-orbit" />
          <!-- 云下载：云朵轮廓 + 落入箭头 -->
          <path d="M33 52a11 11 0 0 1 2-21.8A15 15 0 0 1 64 34a10 10 0 0 1-1 19.9" fill="none" stroke="rgba(255,255,255,0.55)" stroke-width="3.2" stroke-linecap="round" />
          <path d="M48 44v22m0 0 9-9m-9 9-9-9" fill="none" stroke="rgba(255,255,255,0.85)" stroke-width="3.4" stroke-linecap="round" stroke-linejoin="round" class="dl-empty-arrow" />
        </svg>
      </div>
      <p class="dl-empty-title">队列空空如也</p>
      <p class="dl-empty-sub">到游戏详情点「下载并安装」，任务会出现在这里</p>
      <router-link to="/" class="dl-btn primary">去逛商店</router-link>
    </div>

    <TransitionGroup v-else name="dl-card" tag="ul" class="queue-list dl-list">
      <li
        v-for="item in items"
        :key="item.id"
        class="queue-card dl-card"
        :class="stateClass(item)"
        :data-state="visualState(item)"
      >
        <!-- 封面 + 环形进度 -->
        <div class="dl-cover">
          <svg class="dl-ring" viewBox="0 0 68 68" aria-hidden="true">
            <circle cx="34" cy="34" :r="RING_R" fill="none" stroke="rgba(255,255,255,0.12)" stroke-width="3" />
            <circle
              cx="34" cy="34" :r="RING_R" fill="none"
              class="dl-ring-fill"
              stroke-width="3" stroke-linecap="round"
              :stroke-dasharray="RING_C.toFixed(2)"
              :stroke-dashoffset="ringOffset(item)"
            />
          </svg>
          <div class="dl-cover-img">
            <SmartImage v-if="item.cover_url" :src="item.cover_url" :alt="item.title" />
            <div v-else class="dl-cover-fallback" aria-hidden="true">
              <svg viewBox="0 0 24 24"><path d="M6 11h4m-2-2v4m6-1h.01M17 10h.01M7 5h10a4 4 0 0 1 4 4v6a3 3 0 0 1-5.2 2L14 15h-4l-1.8 2A3 3 0 0 1 3 15V9a4 4 0 0 1 4-4Z" fill="none" stroke="currentColor" stroke-width="1.6" stroke-linecap="round" stroke-linejoin="round"/></svg>
            </div>
            <!-- 下载中：底部往上填充的进度蒙层 -->
            <div
              v-if="item.status === 'downloading'"
              class="dl-cover-fill"
              :style="{ height: `${Math.min(100, progressOf(item))}%` }"
              aria-hidden="true"
            />
            <!-- 暂停/失败：中央状态角标 -->
            <div v-if="item.status === 'paused'" class="dl-cover-badge" aria-hidden="true">
              <svg viewBox="0 0 24 24"><path d="M9 6v12M15 6v12" stroke="currentColor" stroke-width="2.6" stroke-linecap="round"/></svg>
            </div>
            <div v-else-if="item.status === 'failed'" class="dl-cover-badge is-failed" aria-hidden="true">
              <svg viewBox="0 0 24 24"><path d="M12 7v6m0 4h.01" stroke="currentColor" stroke-width="2.6" stroke-linecap="round"/></svg>
            </div>
            <div v-else-if="item.status === 'done'" class="dl-cover-badge is-done" aria-hidden="true">
              <svg viewBox="0 0 24 24"><path d="m6 12.5 4 4L18 8.5" fill="none" stroke="currentColor" stroke-width="2.6" stroke-linecap="round" stroke-linejoin="round"/></svg>
            </div>
          </div>
        </div>

        <!-- 主体信息 -->
        <div class="queue-main dl-main">
          <div class="dl-topline">
            <strong class="dl-name" :title="item.title">{{ item.title }}</strong>
            <span class="queue-status dl-status" :data-status="visualState(item)">
              <span v-if="item.status === 'downloading'" class="dl-status-pulse" aria-hidden="true" />
              {{ statusLabelForItem(item) }}
            </span>
          </div>

          <div class="dl-tags">
            <span v-if="formatChip(item)" class="dl-tag fmt">{{ formatChip(item) }}</span>
            <span v-if="targetChip(item)" class="dl-tag">
              <svg viewBox="0 0 24 24" class="dl-tag-ico"><path d="M4 13h16M6 13l1.5-6h9L18 13m-14 0v4a1 1 0 0 0 1 1h14a1 1 0 0 0 1-1v-4m-4 2h.01" fill="none" stroke="currentColor" stroke-width="1.6" stroke-linecap="round" stroke-linejoin="round"/></svg>
              {{ targetChip(item) }}
            </span>
            <span v-if="item.resume_supported && item.status !== 'done'" class="dl-tag">断点续传</span>
            <span v-if="item.size_mb && !bytesTotalOf(item)" class="dl-tag">约 {{ formatBytesShort(Number(item.size_mb) * 1024 * 1024) }}</span>
          </div>

          <!-- 进度条 -->
          <div class="queue-progress dl-progress">
            <div class="queue-progress-bar dl-bar" :data-state="visualState(item)" aria-hidden="true">
              <span :style="{ width: `${Math.min(100, progressOf(item))}%` }">
                <i v-if="item.status === 'downloading'" class="dl-bar-shine" />
              </span>
            </div>
            <div class="queue-progress-meta dl-meta">
              <span class="dl-percent">{{ progressText(item) }}</span>
              <span class="dl-bytes">{{ sizeLine(item) }}</span>
              <span class="dl-meta-right">
                <template v-if="item.status === 'downloading'">
                  <span class="dl-rate" :data-tier="speedTier(item)">
                    <svg viewBox="0 0 24 24" class="dl-rate-arrow" aria-hidden="true"><path d="M12 5v12m0 0 4-4m-4 4-4-4" fill="none" stroke="currentColor" stroke-width="2.4" stroke-linecap="round" stroke-linejoin="round"/></svg>
                    {{ speedLine(item) || "…" }}
                  </span>
                  <span v-if="etaLine(item)" class="dl-eta">{{ etaLine(item) }}</span>
                </template>
                <template v-else-if="remainLine(item)">
                  <span class="dl-eta">{{ remainLine(item) }}</span>
                </template>
              </span>
            </div>
          </div>

          <!-- 路径 / 安装信息 / 错误 -->
          <p class="queue-path dl-path" :title="pathLabel(item)">
            <svg viewBox="0 0 24 24" class="dl-path-ico" aria-hidden="true"><path d="M3 7a2 2 0 0 1 2-2h4l2 2h8a2 2 0 0 1 2 2v8a2 2 0 0 1-2 2H5a2 2 0 0 1-2-2V7Z" fill="none" stroke="currentColor" stroke-width="1.6" stroke-linejoin="round"/></svg>
            {{ pathLabel(item) }}
          </p>
          <p v-if="item.status === 'failed' && item.error" class="queue-path queue-error dl-fail-text">
            {{ errorText(item.error) }}
          </p>
          <p v-if="item.install_message" class="queue-path dl-install-text" :class="{ ok: item.install_ok === true, bad: item.install_ok === false }">
            {{ item.install_message }}
          </p>
          <p v-if="hasAddonInstallFailure(item)" class="queue-addon-fail dl-addon-text">
            {{ item.addon_fail_reason || "DLC/插件安装失败" }}
          </p>
        </div>

        <!-- 操作按钮（图标圆钮） -->
        <div class="queue-actions dl-actions">
          <button
            v-if="canPause(item)"
            type="button"
            class="dl-action"
            data-tip="暂停"
            :disabled="pausingId === item.id"
            @click="pauseItem(item)"
          >
            <svg viewBox="0 0 24 24"><path d="M9 6v12M15 6v12" stroke="currentColor" stroke-width="2.4" stroke-linecap="round"/></svg>
          </button>
          <button
            v-if="canStart(item) || canResume(item)"
            type="button"
            class="dl-action primary"
            :data-tip="canStart(item) ? '立即开始' : '继续下载'"
            :disabled="resumingId === item.id"
            @click="canStart(item) ? startQueued(item) : resumeItem(item)"
          >
            <!-- 下载语义：向下箭头 + 底部托盘，不用播放器三角 -->
            <svg viewBox="0 0 24 24"><path d="M12 4v10m0 0 4.5-4.5M12 14 7.5 9.5M5 19h14" fill="none" stroke="currentColor" stroke-width="2.2" stroke-linecap="round" stroke-linejoin="round"/></svg>
          </button>
          <button
            v-if="hasAddonInstallFailure(item)"
            type="button"
            class="dl-action warn"
            data-tip="重装附加内容"
            :disabled="reinstallingId === item.id"
            @click="reinstallAddons(item)"
          >
            <svg viewBox="0 0 24 24"><path d="M20 12a8 8 0 1 1-2.34-5.66M20 4v4h-4" fill="none" stroke="currentColor" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"/></svg>
          </button>
          <button
            v-if="isCancellableDownload(item)"
            type="button"
            class="dl-action danger"
            data-tip="取消下载"
            :disabled="cancellingId === item.id"
            @click="cancelItem(item)"
          >
            <svg viewBox="0 0 24 24"><path d="M6 6l12 12M18 6 6 18" fill="none" stroke="currentColor" stroke-width="2.2" stroke-linecap="round"/></svg>
          </button>
          <button
            v-if="isClearableDownload(item)"
            type="button"
            class="dl-action danger"
            data-tip="清除任务"
            :disabled="removingId === item.id"
            @click="removeItem(item)"
          >
            <svg viewBox="0 0 24 24"><path d="M5 7h14M10 7V5h4v2m-7 0 1 12h8l1-12" fill="none" stroke="currentColor" stroke-width="1.9" stroke-linecap="round" stroke-linejoin="round"/></svg>
          </button>
        </div>
      </li>
    </TransitionGroup>
  </section>
</template>
