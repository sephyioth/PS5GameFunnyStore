<script setup>
import { computed, onMounted, onUnmounted, ref, watch } from "vue";
import { useRoute, useRouter } from "vue-router";
import { request } from "../api/http.js";
import { favoriteErrorText } from "../api/favorites.js";
import { wishlistErrorText } from "../api/wishlists.js";
import { renderMarkdown } from "../utils/markdown.js";
import SmartImage from "../components/SmartImage.vue";
import {
  formatGb,
  targetHasSpace,
  targetSelectable,
  usageLabel,
  usagePercent,
} from "../api/storage.js";

const route = useRoute();
const router = useRouter();
const game = ref(null);
const missing = ref(false);
const error = ref("");
const downloadMsg = ref("");
const downloading = ref(false);
/** 当前游戏在本机下载队列中的条目（下载中/排队等） */
const queueDownload = ref(null);
let downloadPollTimer = null;
const installOpen = ref(false);
const storage = ref(null);
const storageError = ref("");
const storageLoading = ref(false);
const selectedTargetId = ref("");
const selectingTarget = ref(false);
const favorited = ref(false);
const favReady = ref(false);
/** 队列/已装/收藏态齐备后再露出主操作，避免「下载」↔「下载中」闪一下 */
const actionsReady = ref(false);
const favBusy = ref(false);
const favMsg = ref("");
const wishlisted = ref(false);
const wishBusy = ref(false);
const wishMsg = ref("");
// 本机已安装状态（ShadowMount exFAT Title ID 扫描）
const installedLocal = ref(null);
const installCheckDone = ref(false);
const bound = ref(false);
const community = ref(null);
const communityLoading = ref(false);
const reviewRating = ref(5);
const reviewBody = ref("");
const reviewBusy = ref(false);
const reviewMsg = ref("");

/** 仅本机/NAS 本地路径且文件真实存在 →「下载并安装」；否则「加入愿望清单」 */
const installable = computed(() => {
  const g = game.value;
  if (!g) return false;
  if (g.installable === true || g.has_nas_file === true) return true;
  const resources = Array.isArray(g.resources) ? g.resources : [];
  return resources.some((r) => {
    if (r.listed === false || r.listed === 0) return false;
    if (r.has_nas_file !== true) return false;
    const local = String(r.resolved_local_path || r.local_path || "").trim();
    return !!local && !local.startsWith("http://") && !local.startsWith("https://");
  });
});

/** 已在本机（ShadowMount exFAT）安装：product_code 命中扫描到的 Title ID */
const isInstalled = computed(() => {
  if (installCheckDone.value !== true) return false;
  return installedLocal.value === true;
});

const ACTIVE_DOWNLOAD_STATUSES = new Set([
  "downloading",
  "queued",
  "paused",
  "waiting_channel",
]);

const isQueueDownloading = computed(() => {
  const item = queueDownload.value;
  return !!(item && ACTIVE_DOWNLOAD_STATUSES.has(item.status));
});

const queueDownloadPercent = computed(() => {
  const item = queueDownload.value;
  if (!item) return 0;
  const done = Number(item.bytes_done) || 0;
  const total =
    Number(item.bytes_total) ||
    (Number(item.size_mb) > 0 ? Math.round(Number(item.size_mb) * 1024 * 1024) : 0);
  if (total > 0 && done >= 0) return Math.min(100, Math.max(0, (100 * done) / total));
  const value = Number(item.progress);
  if (Number.isFinite(value) && value >= 0) return Math.min(100, Math.max(0, value));
  return 0;
});

const queueDownloadLabel = computed(() => {
  const item = queueDownload.value;
  if (!item) return "";
  const p = queueDownloadPercent.value;
  if (item.status === "queued") return p > 0 ? `排队中 ${Math.round(p)}%` : "排队中";
  if (item.status === "paused") return `已暂停 ${Math.round(p)}%`;
  if (item.status === "waiting_channel") return "等待下载通道";
  if (item.status === "downloading" && p > 0 && p < 100) {
    return `下载中 ${p.toFixed(1)}%`;
  }
  return `下载中 ${Math.round(p)}%`;
});

const recentDownloads = computed(() =>
  (community.value?.recent_downloads || []).slice(0, 10),
);

const playingCount = computed(() => Number(community.value?.playing?.count) || 0);
const playingPlayers = computed(() =>
  (community.value?.playing?.players || []).slice(0, 12),
);

const ratingCount = computed(() => Number(community.value?.rating?.count) || 0);
const ratingAverage = computed(() => Number(community.value?.rating?.average) || 0);

/** 半圆仪表：平均分映射到 0–180° 弧长 */
const ratingGauge = computed(() => {
  const avg = Math.max(0, Math.min(5, ratingAverage.value));
  const ratio = avg / 5;
  const radius = 54;
  const circumference = Math.PI * radius;
  const dash = circumference * ratio;
  return {
    radius,
    circumference,
    dash,
    gap: circumference - dash,
    label: avg.toFixed(1),
  };
});

const ratingBars = computed(() => {
  const dist = community.value?.rating?.distribution || {};
  const total = ratingCount.value || 1;
  return [5, 4, 3, 2, 1].map((star) => {
    const count = Number(dist[String(star)] || 0);
    return {
      star,
      count,
      percent: Math.round((count / total) * 100),
    };
  });
});

const shotIndex = ref(0);
const lightboxOpen = ref(false);
const lightboxIndex = ref(0);

const infoRows = computed(() => {
  const g = game.value;
  if (!g) return [];
  return [
    { label: "平台", value: g.platform_label || g.platform || "—" },
    { label: "类型", value: g.game_type || "—" },
    { label: "评分", value: g.rating_score ? `${g.rating_score} 分` : "—" },
    { label: "发行商", value: g.publisher || "—" },
    { label: "开发商", value: g.developer || "—" },
    { label: "语言", value: (g.languages || []).join("、") || "—" },
    { label: "发行日期", value: g.release_date || "—" },
    { label: "版本", value: g.version || "—" },
    { label: "游戏 ID", value: g.product_code || "—" },
    { label: "格式", value: g.package_format || "—" },
    { label: "固件", value: g.firmware_requirement || "—" },
    { label: "容量", value: formatGameSize(g) },
  ];
});

/** NAS 实际占用（games.size_mb）→ 十进制 GB/MB 文本（与群晖/网盘口径一致） */
function formatGameSize(g) {
  const mb = Number(g?.size_mb) || 0;
  if (mb <= 0) return "—";
  const bytes = mb * 1024 * 1024;
  if (bytes < 1e9) return `${Math.max(1, Math.round(bytes / 1e6))} MB`;
  const gb = bytes / 1e9;
  return `${gb >= 100 ? Math.round(gb) : gb.toFixed(1)} GB`;
}

/** 详情页介绍区上方的元信息：类型 / 评分 / 容量（标签改走弹幕气泡） */
const introMeta = computed(() => {
  const g = game.value;
  if (!g) return null;
  const chips = [
    ...(g.game_type ? [{ text: g.game_type, kind: "type" }] : []),
    ...(g.rating_score
      ? [{ text: `★ ${g.rating_score}`, kind: "rating" }]
      : []),
    ...(Number(g.size_mb) > 0 || Number(g.size_gb) > 0
      ? [{ text: formatGameSize(g), kind: "size" }]
      : []),
  ];
  if (!chips.length && !g.intro_md && !danmakuTags.value.length) return null;
  return { chips };
});

/** taxonomy「游戏类型」分组下的全部标签 */
const genreTags = ref([]);

/** 稳定伪随机：同一 id 每次布局一致 */
function hashSeed(text) {
  let h = 2166136261;
  const s = String(text || "");
  for (let i = 0; i < s.length; i += 1) {
    h ^= s.charCodeAt(i);
    h = Math.imul(h, 16777619);
  }
  return h >>> 0;
}

/**
 * 弹幕气泡：游戏类型分组全量标签 + 本游戏其它标签。
 * 本游戏已打上的标签高亮（active）。
 */
const danmakuTags = computed(() => {
  const g = game.value;
  const owned = new Map();
  for (const t of g?.tags || []) {
    if (!t?.name) continue;
    const key = String(t.id || t.name).toLowerCase();
    owned.set(key, t);
    owned.set(String(t.name).toLowerCase(), t);
  }
  const seen = new Set();
  const pool = [];
  const push = (t, source) => {
    if (!t?.name) return;
    const key = String(t.id || t.name).toLowerCase();
    if (seen.has(key)) return;
    seen.add(key);
    const seed = hashSeed(key);
    const active = owned.has(key) || owned.has(String(t.name).toLowerCase());
    pool.push({
      key: `${source}-${key}`,
      text: t.name,
      color: t.color || "",
      active,
      source,
      seed,
      size: 0.78 + ((seed % 5) * 0.06),
    });
  };
  for (const t of genreTags.value) push(t, "genre");
  for (const t of g?.tags || []) push(t, "game");
  // 若本游戏有自由文本类型且不在列表里，也塞进弹幕
  if (g?.game_type) {
    push({ id: `type:${g.game_type}`, name: g.game_type, color: "#8fd0ff" }, "type");
  }
  return pool;
});

/* ── 单队列弹幕：所有标签进同一个池子，同屏最多 5 行并行 ── */
const MAX_ROW_BUBBLES = 5;
const activeBubbles = ref([]);
const reducedMotion =
  typeof window !== "undefined" &&
  !!window.matchMedia?.("(prefers-reduced-motion: reduce)")?.matches;
let flyQueue = [];
let bubbleSeq = 0;
let spawnTimer = 0;
let flyTimers = [];

function shuffleList(list) {
  const arr = [...list];
  for (let i = arr.length - 1; i > 0; i -= 1) {
    const j = Math.floor(Math.random() * (i + 1));
    [arr[i], arr[j]] = [arr[j], arr[i]];
  }
  return arr;
}

function stopFlyLoop() {
  if (spawnTimer) {
    window.clearTimeout(spawnTimer);
    spawnTimer = 0;
  }
  flyTimers.forEach((t) => window.clearTimeout(t));
  flyTimers = [];
  activeBubbles.value = [];
}

/** 把封面上半区划成 5 条隐形行，随机挑一条还没满的 */
const LANE_COUNT = 5;
function pickLane() {
  const lanes = Array.from({ length: LANE_COUNT }, (_, i) => i);
  const free = lanes.filter(
    (i) =>
      activeBubbles.value.filter((b) => Math.round((b.top - 4) / (34 / (LANE_COUNT - 1))) === i)
        .length < MAX_ROW_BUBBLES,
  );
  const pool = free.length ? free : lanes;
  return pool[Math.floor(Math.random() * pool.length)];
}

function spawnBubble(initialDelay = 0) {
  if (!flyQueue.length) return;
  // 出队一个，用完塞回队尾，循环播放
  const tag = flyQueue.shift();
  flyQueue.push(tag);
  const uid = (bubbleSeq += 1);
  // 飞过封面：约 14–20 秒，比原先 7–11 秒更慢、更好认
  const dur = 14 + Math.random() * 6;
  // 5 条隐形行覆盖 4%~38%，行内不再一格一个，可并行多个
  const laneIdx = pickLane();
  const laneGap = 34 / (LANE_COUNT - 1);
  const top = 4 + laneIdx * laneGap + (Math.random() * 2 - 1);
  const bubble = {
    uid,
    tag,
    dur,
    delay: initialDelay,
    reverse: Math.random() < 0.3,
    top,
  };
  activeBubbles.value.push(bubble);
  const ttl = (initialDelay < 0 ? dur + initialDelay : dur) * 1000 + 120;
  flyTimers.push(
    window.setTimeout(() => {
      activeBubbles.value = activeBubbles.value.filter((b) => b.uid !== uid);
    }, ttl),
  );
}

function scheduleNextSpawn() {
  // 出泡间隔约 1.4–2.8 秒，避免刷屏
  const gap = 1400 + Math.random() * 1400;
  spawnTimer = window.setTimeout(() => {
    spawnBubble(0);
    scheduleNextSpawn();
  }, gap);
}

function startFlyLoop() {
  stopFlyLoop();
  if (reducedMotion || !danmakuTags.value.length) return;
  flyQueue = shuffleList(danmakuTags.value);
  // 开场少量预置，避免一上来就塞满
  const warmup = Math.min(3, flyQueue.length);
  for (let i = 0; i < warmup; i += 1) {
    spawnBubble(-Math.random() * 8);
  }
  scheduleNextSpawn();
}

watch(danmakuTags, () => startFlyLoop(), { immediate: true });
onUnmounted(stopFlyLoop);

async function loadGenreTags() {
  try {
    const data = await request("/api/taxonomy");
    const groups = data?.tag_groups || [];
    const genre =
      groups.find((g) => g.code === "genre" || g.id === "genre" || g.name === "游戏类型") || null;
    genreTags.value = (genre?.tags || []).filter((t) => t && t.name && t.status !== "inactive");
  } catch {
    genreTags.value = [];
  }
}

// AI 打标生成的游戏介绍（Markdown 渲染）
const introHtml = computed(() => renderMarkdown(game.value?.intro_md || ""));

const screenshots = computed(() => {
  const list = game.value?.screenshots || [];
  return list
    .map((s) => ({
      url: typeof s === "string" ? s : s?.url,
      caption: typeof s === "string" ? "" : s?.caption || "",
    }))
    .filter((s) => s.url);
});

const storageTargets = computed(() => storage.value?.targets || []);

const selectedTarget = computed(
  () => storageTargets.value.find((item) => item.id === selectedTargetId.value) || null,
);

const needMb = computed(() => Number(game.value?.size_mb) || 0);

const selectedHasSpace = computed(() => targetHasSpace(selectedTarget.value, needMb.value));

const anyTargetHasSpace = computed(() =>
  storageTargets.value.some((item) => targetHasSpace(item, needMb.value)),
);

const canConfirmInstall = computed(
  () =>
    targetSelectable(selectedTarget.value) &&
    selectedHasSpace.value &&
    !downloading.value &&
    !isQueueDownloading.value &&
    !selectingTarget.value &&
    !storageLoading.value,
);

const activeShot = computed(() => {
  const list = screenshots.value;
  if (!list.length) return null;
  const idx = ((shotIndex.value % list.length) + list.length) % list.length;
  return list[idx];
});

const lightboxCurrent = computed(() => {
  const list = screenshots.value;
  if (!list.length) return null;
  const idx = ((lightboxIndex.value % list.length) + list.length) % list.length;
  return list[idx];
});

function selectShot(index) {
  if (!screenshots.value.length) return;
  shotIndex.value = Math.max(0, Math.min(index, screenshots.value.length - 1));
}

function shotPrev() {
  const n = screenshots.value.length;
  if (n <= 1) return;
  shotIndex.value = (shotIndex.value - 1 + n) % n;
}

function shotNext() {
  const n = screenshots.value.length;
  if (n <= 1) return;
  shotIndex.value = (shotIndex.value + 1) % n;
}

function openLightbox(index = shotIndex.value) {
  if (!screenshots.value.length) return;
  lightboxIndex.value = Math.max(0, Math.min(index, screenshots.value.length - 1));
  lightboxOpen.value = true;
}

function closeLightbox() {
  lightboxOpen.value = false;
}

function lightboxPrev() {
  const n = screenshots.value.length;
  if (n <= 1) return;
  lightboxIndex.value = (lightboxIndex.value - 1 + n) % n;
}

function lightboxNext() {
  const n = screenshots.value.length;
  if (n <= 1) return;
  lightboxIndex.value = (lightboxIndex.value + 1) % n;
}

function goBack() {
  /* 详情是 Tab 叠层：back 关掉叠层，底下列表滚动位置仍在 */
  if (window.history.state?.back || window.history.length > 1) {
    router.back();
    return;
  }
  router.replace("/");
}

/** 查询本机是否已安装：经 ShadowMountPlus /api/v1/games 的 Title ID 列表匹配 product_code */
async function loadInstalledState() {
  installedLocal.value = null;
  installCheckDone.value = false;
  const g = game.value;
  if (!g?.id || !g.product_code) {
    installCheckDone.value = true;
    return;
  }
  try {
    const data = await request("/api/client/installed/check", {
      method: "POST",
      body: JSON.stringify({ product_codes: { [g.id]: g.product_code } }),
    });
    installedLocal.value = !!data?.installed?.[String(g.id)];
  } catch {
    installedLocal.value = null;
  } finally {
    installCheckDone.value = true;
  }
}

async function ensureSessionBound() {
  try {
    const data = await request("/api/client/session", { silent: true });
    if (data?.bound) {
      bound.value = true;
      return true;
    }
  } catch {
    /* ignore */
  }
  return false;
}

async function loadFavorite() {
  favorited.value = false;
  wishlisted.value = false;
  bound.value = false;
  if (!game.value?.id) return;
  try {
    const [fav, wish] = await Promise.all([
      request(`/api/client/favorites/${game.value.id}`),
      request(`/api/client/wishlists/${game.value.id}`),
    ]);
    bound.value = !!fav.bound || !!wish.bound;
    favorited.value = !!fav.favorited;
    wishlisted.value = !!wish.wishlisted;
    if (fav.warning) favMsg.value = favoriteErrorText(fav.warning);
    if (wish.warning) wishMsg.value = wishlistErrorText(wish.warning);
  } catch {
    favorited.value = false;
    wishlisted.value = false;
  }
  // 详情页收藏/心愿单复用本次登录 License，不再弹出二次填写
  if (!bound.value) await ensureSessionBound();
}

function stopDownloadPoll() {
  if (downloadPollTimer) {
    clearInterval(downloadPollTimer);
    downloadPollTimer = null;
  }
}

async function refreshQueueDownload() {
  const gid = Number(game.value?.id);
  if (!Number.isInteger(gid) || gid <= 0) {
    queueDownload.value = null;
    return;
  }
  try {
    const data = await request("/api/client/downloads", { silent: true });
    const items = Array.isArray(data?.items) ? data.items : [];
    const hit = items.find(
      (item) =>
        Number(item.game_id) === gid && ACTIVE_DOWNLOAD_STATUSES.has(String(item.status || "")),
    );
    queueDownload.value = hit || null;
    if (!hit) stopDownloadPoll();
  } catch {
    /* 轮询失败不打扰详情 */
  }
}

function startDownloadPoll() {
  stopDownloadPoll();
  downloadPollTimer = setInterval(() => {
    refreshQueueDownload();
  }, 1200);
}

async function addFavorite() {
  const data = await request("/api/client/favorites", {
    method: "POST",
    body: JSON.stringify({
      game_id: game.value.id,
      title: game.value.title,
      cover_url: game.value.cover_url || "",
      platform: game.value.platform || "",
      platform_label: game.value.platform_label || "",
    }),
  });
  favorited.value = true;
  favMsg.value = data.synced === false ? "已加入本机收藏，云端稍后同步" : "已加入收藏";
}

async function toggleFavorite() {
  if (!game.value?.id || favBusy.value) return;
  favMsg.value = "";
  if (!bound.value && !(await ensureSessionBound())) {
    favMsg.value = "当前未登录，请先在启动页用 License 登录";
    return;
  }
  favBusy.value = true;
  try {
    if (favorited.value) {
      const data = await request(`/api/client/favorites/${game.value.id}`, { method: "DELETE" });
      favorited.value = false;
      favMsg.value = data.synced === false ? "已从本机移除，云端稍后同步" : "已取消收藏";
      return;
    }
    await addFavorite();
  } catch (err) {
    if (err?.payload?.error === "license_missing") {
      bound.value = false;
      favMsg.value = "登录已失效，请回到启动页重新登录";
      return;
    }
    favMsg.value = favoriteErrorText(err);
  } finally {
    favBusy.value = false;
  }
}

async function addWishlist() {
  const data = await request("/api/client/wishlists", {
    method: "POST",
    body: JSON.stringify({
      game_id: game.value.id,
      title: game.value.title,
      cover_url: game.value.cover_url || "",
      platform: game.value.platform || "",
      platform_label: game.value.platform_label || "",
    }),
  });
  wishlisted.value = true;
  window.dispatchEvent(new CustomEvent("gamefun:wishlists-changed"));
  if (data.synced === false) {
    wishMsg.value = "已加入本机心愿单，云端稍后同步并通知管理员";
  } else {
    wishMsg.value = "已加入心愿单，已通知管理员补 NAS 安装包";
  }
}

async function toggleWishlist() {
  if (!game.value?.id || wishBusy.value || installable.value) return;
  wishMsg.value = "";
  if (!bound.value && !(await ensureSessionBound())) {
    wishMsg.value = "当前未登录，请先在启动页用 License 登录";
    return;
  }
  wishBusy.value = true;
  try {
    if (wishlisted.value) {
      const data = await request(`/api/client/wishlists/${game.value.id}`, { method: "DELETE" });
      wishlisted.value = false;
      window.dispatchEvent(new CustomEvent("gamefun:wishlists-changed"));
      wishMsg.value = data.synced === false ? "已从本机移除，云端稍后同步" : "已移出心愿单";
      return;
    }
    await addWishlist();
  } catch (err) {
    if (err?.payload?.error === "license_missing") {
      bound.value = false;
      wishMsg.value = "登录已失效，请回到启动页重新登录";
      return;
    }
    wishMsg.value = wishlistErrorText(err);
  } finally {
    wishBusy.value = false;
  }
}

function closeInstall() {
  if (downloading.value) return;
  installOpen.value = false;
}

async function loadStorage() {
  storageError.value = "";
  storageLoading.value = true;
  try {
    const data = await request("/api/client/storage");
    storage.value = data;
    const preferred =
      data.selected_id ||
      data.targets?.find((item) => targetHasSpace(item, needMb.value))?.id ||
      data.targets?.find((item) => targetSelectable(item))?.id ||
      "";
    selectedTargetId.value = preferred;
  } catch {
    storage.value = null;
    selectedTargetId.value = "";
    storageError.value = "本机存储信息暂时读不到";
  } finally {
    storageLoading.value = false;
  }
}

async function openInstallModal() {
  if (!game.value?.id || downloading.value || isQueueDownloading.value) return;
  downloadMsg.value = "";
  installOpen.value = true;
  await loadStorage();
}

async function selectTarget(targetId) {
  if (!targetId || selectingTarget.value || targetId === selectedTargetId.value) return;
  const target = storageTargets.value.find((item) => item.id === targetId);
  if (!targetSelectable(target)) return;
  selectingTarget.value = true;
  /* 先本地选中，避免接口回写错误 selected_id 时看起来“点了没反应” */
  selectedTargetId.value = targetId;
  try {
    const data = await request("/api/client/storage/selection", {
      method: "PUT",
      body: JSON.stringify({ target_id: targetId }),
    });
    storage.value = data;
    const fromServer = data.selected_id || data.selected || "";
    if (
      fromServer &&
      (data.targets || []).some((item) => item.id === fromServer && targetSelectable(item))
    ) {
      selectedTargetId.value = fromServer;
    } else {
      selectedTargetId.value = targetId;
    }
  } catch {
    selectedTargetId.value = targetId;
  } finally {
    selectingTarget.value = false;
  }
}

function describeTarget(target) {
  if (!target) return "";
  return `${target.label}（${target.install_path}）· 剩余 ${formatGb(target.free_gb)}`;
}

function formatCommunityTime(value) {
  if (!value) return "";
  return String(value).replace("T", " ").replace(/\.\d+Z$/, "").replace("Z", "");
}

async function loadCommunity() {
  if (!game.value?.id) {
    community.value = null;
    return;
  }
  communityLoading.value = true;
  try {
    const data = await request(`/api/games/${game.value.id}/community`);
    community.value = data;
  } catch {
    community.value = { recent_downloads: [], reviews: [], rating: { count: 0, average: 0 } };
  } finally {
    communityLoading.value = false;
  }
}

async function submitReview() {
  if (!game.value?.id || reviewBusy.value) return;
  reviewMsg.value = "";
  if (!bound.value && !(await ensureSessionBound())) {
    reviewMsg.value = "当前未登录，请先在启动页用 License 登录";
    return;
  }
  const rating = Number(reviewRating.value);
  if (!Number.isInteger(rating) || rating < 1 || rating > 5) {
    reviewMsg.value = "请选择 1–5 星评分";
    return;
  }
  reviewBusy.value = true;
  try {
    await request("/api/client/reviews", {
      method: "POST",
      body: JSON.stringify({
        game_id: game.value.id,
        rating,
        body: String(reviewBody.value || "").trim(),
      }),
    });
    reviewMsg.value = "评价已发布";
    reviewBody.value = "";
    reviewRating.value = 5;
    await loadCommunity();
  } catch (err) {
    const code = err?.payload?.error;
    if (code === "license_missing") {
      bound.value = false;
      reviewMsg.value = "登录已失效，请回到启动页重新登录";
    } else if (code === "review_too_fast") {
      const sec = Number(err?.payload?.retry_after) || 30;
      reviewMsg.value = `评价太快了，请 ${sec} 秒后再试`;
    } else if (code === "rate_limited") {
      const sec = Number(err?.payload?.retry_after) || 60;
      reviewMsg.value = `请求过于频繁，请 ${sec} 秒后再试`;
    } else {
      reviewMsg.value = "评价发布失败，请稍后重试";
    }
  } finally {
    reviewBusy.value = false;
  }
}

async function load() {
  missing.value = false;
  error.value = "";
  downloadMsg.value = "";
  favMsg.value = "";
  wishMsg.value = "";
  reviewMsg.value = "";
  favReady.value = false;
  actionsReady.value = false;
  installOpen.value = false;
  queueDownload.value = null;
  stopDownloadPoll();
  game.value = null;
  community.value = null;
  shotIndex.value = 0;
  closeLightbox();
  try {
    game.value = await request(`/api/games/${route.params.id}`);
    await Promise.all([
      loadFavorite(),
      loadCommunity(),
      loadInstalledState(),
      loadGenreTags(),
      refreshQueueDownload(),
    ]);
    favReady.value = true;
    actionsReady.value = true;
    if (queueDownload.value) startDownloadPoll();
  } catch (err) {
    const code = err?.payload?.error;
    missing.value = code === "game_not_found";
    if (code === "browse_temp_blocked" || code === "access_banned") {
      error.value =
        code === "access_banned"
          ? "访问已被封禁，请联系管理员解封"
          : "浏览过于频繁，已暂时限制访问，请稍后再试";
    } else if (!missing.value) {
      error.value = "商店接口暂不可用";
    }
  }
}

/** 从 product_code（如 PPSA13195/PPSA13197）提取 Title ID，重装时定位 exFAT 旧目录 */
function titleIdsFromProductCode(code) {
  const text = String(code || "");
  if (!text) return [];
  const out = new Set();
  const re = /\b(PPSA|CUSA|NPWR)[0-9]{4,6}\b/gi;
  let m;
  while ((m = re.exec(text)) !== null) out.add(m[0].toUpperCase());
  return [...out];
}

async function confirmInstall() {
  if (!game.value?.id || !canConfirmInstall.value) return;
  downloading.value = true;
  downloadMsg.value = "";
  try {
    const data = await request("/api/client/download", {
      method: "POST",
      body: JSON.stringify({
        game_id: game.value.id,
        target_id: selectedTarget.value.id,
        size_mb: needMb.value,
        title: game.value.title,
        cover_url: game.value.cover_url || "",
        package_format: game.value.package_format || "",
        was_installed: isInstalled.value,
        title_ids: titleIdsFromProductCode(game.value.product_code),
      }),
    });
    if (data.storage) {
      storage.value = data.storage;
      selectedTargetId.value = data.storage.selected_id || selectedTarget.value.id;
    }
    installOpen.value = false;
    const targetLabel = describeTarget(data.target || selectedTarget.value);
    downloadMsg.value = data.waiting_channel
      ? `已加入下载队列：${targetLabel}。下载通道尚未配置，可在「下载」里查看。`
      : isInstalled.value
        ? `已加入重装队列：${targetLabel}。将覆盖本机已有安装。`
        : `已加入下载队列：${targetLabel}`;
    await refreshQueueDownload();
    if (queueDownload.value) startDownloadPoll();
  } catch (err) {
    const payload = err?.payload || {};
    if (payload.storage) {
      storage.value = payload.storage;
      selectedTargetId.value = payload.storage.selected_id || selectedTargetId.value;
    }
    const code = payload.error || "";
    if (code === "not_enough_space") {
      downloadMsg.value = "空间不足，已阻止安装。请先到「下载」页管理并释放空间。";
    } else if (code === "target_unavailable") {
      downloadMsg.value = "所选磁盘当前不可用";
    } else {
      downloadMsg.value = "暂时无法下载，请稍后重试";
    }
  } finally {
    downloading.value = false;
  }
}

function onKeydown(event) {
  if (installOpen.value) {
    if (event.key === "Escape") {
      event.preventDefault();
      closeInstall();
    }
    return;
  }
  if (lightboxOpen.value) {
    if (event.key === "Escape") {
      event.preventDefault();
      closeLightbox();
    } else if (event.key === "ArrowLeft") {
      event.preventDefault();
      lightboxPrev();
    } else if (event.key === "ArrowRight") {
      event.preventDefault();
      lightboxNext();
    }
    return;
  }
  if (!screenshots.value.length) return;
  if (event.key === "ArrowLeft") {
    event.preventDefault();
    shotPrev();
  } else if (event.key === "ArrowRight") {
    event.preventDefault();
    shotNext();
  }
}

onMounted(() => {
  window.addEventListener("keydown", onKeydown);
  load();
});
onUnmounted(() => {
  window.removeEventListener("keydown", onKeydown);
  stopDownloadPoll();
});
watch(() => route.params.id, load);
</script>

<template>
  <section class="page detail-page">
    <div class="detail-toolbar">
      <button type="button" class="back-link" @click="goBack">← 返回</button>
    </div>

    <p v-if="missing" class="message">未找到该游戏</p>
    <p v-else-if="error" class="message">{{ error }}</p>

    <article v-else-if="game" class="detail-float detail-float-enter">
      <div class="detail-float-head">
        <div class="detail-heading">
          <h1 class="detail-title">{{ game.title }}</h1>
          <p v-if="game.product_code" class="detail-product-code">{{ game.product_code }}</p>
          <p v-if="installable" class="detail-ready-pill" title="NAS 已有安装包，可直接下载安装">
            <svg class="detail-ready-icon" viewBox="0 0 24 24" aria-hidden="true">
              <path
                d="M12 4.6v8.8"
                fill="none"
                stroke="currentColor"
                stroke-width="2.6"
                stroke-linecap="round"
              />
              <path
                d="M7.6 9.6 12 14l4.4-4.4"
                fill="none"
                stroke="currentColor"
                stroke-width="2.6"
                stroke-linecap="round"
                stroke-linejoin="round"
              />
              <path
                d="M5.4 18.8h13.2"
                fill="none"
                stroke="currentColor"
                stroke-width="2.6"
                stroke-linecap="round"
              />
            </svg>
          </p>
        </div>
        <div class="detail-actions" :class="{ 'is-ready': actionsReady }">
          <template v-if="!actionsReady">
            <span class="action-skel action-skel-fav" aria-hidden="true" />
            <span class="action-skel action-skel-install" aria-hidden="true" />
          </template>
          <template v-else>
            <button
              type="button"
              class="fav-btn"
              :class="{ on: favorited }"
              :disabled="favBusy"
              @click="toggleFavorite"
            >
              {{ favBusy ? "处理中…" : favorited ? "已收藏" : "加入收藏" }}
            </button>
            <button
              v-if="isQueueDownloading"
              type="button"
              class="install-btn downloading"
              disabled
            >
              {{ queueDownloadLabel }}
            </button>
            <button
              v-else-if="installable"
              type="button"
              class="install-btn"
              :class="{ reinstall: isInstalled }"
              :disabled="downloading"
              @click="openInstallModal"
            >
              <template v-if="isInstalled">↻ 重新安装</template>
              <template v-else>下载并安装</template>
            </button>
            <button
              v-else
              type="button"
              class="install-btn"
              :class="{ on: wishlisted }"
              :disabled="wishBusy"
              @click="toggleWishlist"
            >
              {{ wishBusy ? "处理中…" : wishlisted ? "已在愿望清单" : "加入愿望清单" }}
            </button>
          </template>
        </div>
      </div>
      <p v-if="favMsg" class="download-toast">{{ favMsg }}</p>
      <p v-if="wishMsg" class="download-toast">{{ wishMsg }}</p>
      <p v-if="downloadMsg" class="download-toast">{{ downloadMsg }}</p>

      <header class="detail-hero">
        <div class="detail-cover-wrap">
          <SmartImage
            v-if="game.cover_url"
            class="detail-cover"
            :src="game.cover_url"
            :alt="game.title"
          />
          <div v-else class="detail-cover cover-fallback">{{ game.title }}</div>
          <!-- 标签弹幕：随机队列，一个飘出去再放下一个 -->
          <div
            v-if="danmakuTags.length"
            class="tag-danmaku"
            aria-hidden="true"
          >
            <span
              v-for="b in activeBubbles"
              :key="b.uid"
              class="tag-bubble fly"
              :class="[
                b.reverse ? 'fly-reverse' : 'fly-forward',
                { on: b.tag.active, dim: !b.tag.active },
              ]"
              :style="{
                top: `${b.top}%`,
                fontSize: `${Math.max(0.58, b.tag.size - 0.14)}rem`,
                animationDuration: `${b.dur}s`,
                animationDelay: `${b.delay}s`,
                ...(b.tag.color
                  ? {
                      color: b.tag.color,
                      borderColor: `${b.tag.color}99`,
                      boxShadow: b.tag.active
                        ? `0 0 12px ${b.tag.color}66`
                        : `0 0 6px ${b.tag.color}33`,
                    }
                  : null),
              }"
            >
              {{ b.tag.text }}
            </span>
          </div>
        </div>
        <div class="detail-main">
          <div class="info-box">
            <dl>
              <template v-for="row in infoRows" :key="row.label">
                <dt>{{ row.label }}</dt>
                <dd>{{ row.value }}</dd>
              </template>
            </dl>
          </div>
        </div>
      </header>

      <!-- AI 打标生成的游戏介绍（Markdown 渲染 + 元信息） -->
      <section v-if="introHtml || introMeta" class="intro-section">
        <div class="intro-panel">
          <div class="intro-head">
            <h2 class="intro-title">游戏介绍</h2>
            <span v-if="introMeta" class="intro-meta-row">
              <span
                v-for="(chip, idx) in introMeta.chips"
                :key="`m-${idx}`"
                class="intro-chip"
                :class="`chip-${chip.kind}`"
              >
                {{ chip.text }}
              </span>
            </span>
          </div>
          <div v-if="introHtml" class="intro-md" v-html="introHtml"></div>
          <p v-else class="intro-empty">该游戏还没有 AI 介绍，可稍后再来看看。</p>
        </div>
      </section>

      <section v-if="screenshots.length && activeShot" class="shot-section">
        <div class="shot-float">
          <div class="shot-float-head">
            <h2>截图</h2>
            <span class="shot-float-meta">
              {{ shotIndex + 1 }} / {{ screenshots.length }}
            </span>
          </div>
          <div class="shot-stage">
            <button
              v-if="screenshots.length > 1"
              type="button"
              class="shot-nav prev"
              aria-label="上一张"
              @click="shotPrev"
            >
              ‹
            </button>
            <button
              type="button"
              class="shot-main"
              title="查看大图"
              @click="openLightbox(shotIndex)"
            >
              <SmartImage
                :src="activeShot.url"
                :alt="activeShot.caption || game.title"
              />
              <span class="shot-hover-hint">点击放大</span>
            </button>
            <button
              v-if="screenshots.length > 1"
              type="button"
              class="shot-nav next"
              aria-label="下一张"
              @click="shotNext"
            >
              ›
            </button>
          </div>
          <div class="shot-thumbs" role="list">
            <button
              v-for="(shot, index) in screenshots"
              :key="shot.url"
              type="button"
              class="shot-thumb"
              :class="{ active: index === shotIndex }"
              role="listitem"
              :aria-label="`截图 ${index + 1}`"
              :title="shot.caption || `截图 ${index + 1}`"
              @click="selectShot(index)"
            >
              <SmartImage :src="shot.url" :alt="''" :preload-margin="80" />
            </button>
          </div>
        </div>
      </section>

      <section class="community-section">
        <div class="community-panel">
          <div class="community-head">
            <h2>正在游玩</h2>
            <p class="community-sub">
              群组内开启「公开游玩记录」的成员（存档扫描 · 已脱敏）
            </p>
          </div>
          <p v-if="communityLoading" class="community-empty">加载中…</p>
          <template v-else-if="playingCount">
            <p class="playing-summary">{{ playingCount }} 人在玩这款游戏</p>
            <ul class="download-feed">
              <li v-for="(item, idx) in playingPlayers" :key="`${item.token_hint}-${idx}`">
                <span class="feed-name">{{ item.display_name }}</span>
                <span class="feed-status">在玩</span>
                <span class="feed-time">{{ formatCommunityTime(item.last_seen_at) }}</span>
              </li>
            </ul>
          </template>
          <p v-else class="community-empty">暂无公开的游玩记录</p>
        </div>

        <div class="community-panel">
          <div class="community-head">
            <h2>朋友动态</h2>
            <p class="community-sub">最近 10 条下载（License 已脱敏）</p>
          </div>
          <p v-if="communityLoading" class="community-empty">加载中…</p>
          <ul v-else-if="recentDownloads.length" class="download-feed">
            <li v-for="item in recentDownloads" :key="item.id">
              <span class="feed-name">{{ item.display_name }}</span>
              <span class="feed-status">{{ item.status_label }}</span>
              <span class="feed-time">{{ formatCommunityTime(item.at) }}</span>
            </li>
          </ul>
          <p v-else class="community-empty">还没有朋友下载过这款游戏</p>
        </div>

        <div class="community-panel">
          <div class="community-head">
            <h2>评价与打分</h2>
          </div>

          <div class="rating-dashboard">
            <div class="rating-gauge" :aria-label="`平均 ${ratingGauge.label} 分，共 ${ratingCount} 人打分`">
              <svg class="rating-gauge-svg" viewBox="0 0 140 86" aria-hidden="true">
                <path
                  class="rating-gauge-track"
                  d="M 16 70 A 54 54 0 0 1 124 70"
                  fill="none"
                  stroke-width="10"
                  stroke-linecap="round"
                />
                <path
                  class="rating-gauge-value"
                  d="M 16 70 A 54 54 0 0 1 124 70"
                  fill="none"
                  stroke-width="10"
                  stroke-linecap="round"
                  :stroke-dasharray="`${ratingGauge.dash} ${ratingGauge.gap}`"
                />
              </svg>
              <div class="rating-gauge-center">
                <strong>{{ ratingCount ? ratingGauge.label : "—" }}</strong>
                <span>/ 5</span>
              </div>
              <p class="rating-gauge-caption">
                {{ ratingCount ? `${ratingCount} 位用户打过分` : "暂无人打分" }}
              </p>
            </div>
            <div class="rating-bars">
              <div v-for="row in ratingBars" :key="row.star" class="rating-bar-row">
                <span class="rating-bar-label">{{ row.star }}★</span>
                <div class="rating-bar-track">
                  <div class="rating-bar-fill" :style="{ width: `${row.percent}%` }" />
                </div>
                <span class="rating-bar-count">{{ row.count }}</span>
              </div>
            </div>
          </div>

          <ul v-if="community?.reviews?.length" class="review-list">
            <li v-for="item in community.reviews" :key="item.id" class="review-item">
              <div class="review-item-head">
                <span class="feed-name">{{ item.display_name }}</span>
                <span class="review-stars" :aria-label="`${item.rating} 星`">
                  <span
                    v-for="n in 5"
                    :key="n"
                    class="star-mini"
                    :class="{ on: n <= item.rating }"
                  >★</span>
                </span>
                <span class="feed-time">{{ formatCommunityTime(item.updated_at || item.created_at) }}</span>
              </div>
              <p v-if="item.body" class="review-body">{{ item.body }}</p>
            </li>
          </ul>
          <p v-else class="community-empty">还没有评价，来写第一条吧</p>

          <form class="review-form review-form-bottom" @submit.prevent="submitReview">
            <p class="review-form-title">写下你的评价</p>
            <div class="star-row" role="radiogroup" aria-label="评分">
              <button
                v-for="n in 5"
                :key="n"
                type="button"
                class="star-btn"
                :class="{ on: n <= reviewRating }"
                :aria-checked="n === reviewRating"
                role="radio"
                @click="reviewRating = n"
              >
                ★
              </button>
              <span class="star-label">{{ reviewRating }} 星</span>
            </div>
            <textarea
              v-model="reviewBody"
              class="review-input"
              rows="3"
              maxlength="1000"
              placeholder="说说玩后感（可选）"
            />
            <div class="review-actions">
              <button class="install-btn" type="submit" :disabled="reviewBusy">
                {{ reviewBusy ? "提交中…" : "发表评价" }}
              </button>
              <p v-if="reviewMsg" class="review-msg">{{ reviewMsg }}</p>
            </div>
          </form>
        </div>
      </section>
    </article>

    <div
      v-if="installOpen"
      class="install-modal"
      role="dialog"
      aria-modal="true"
      aria-label="选择安装位置"
      @click.self="closeInstall"
    >
      <div class="install-dialog">
        <div class="install-dialog-head">
          <div>
            <h2>{{ isInstalled ? "重新安装" : "选择安装位置" }}</h2>
            <p class="install-dialog-sub">
              {{ storage?.mode_label || "本机" }}
              <template v-if="isInstalled"> · 本机已安装过这款游戏，重装会覆盖同名目录/包</template>
              <template v-if="needMb"> · 本游戏约 {{ formatGb(needMb / 1024) }}</template>
            </p>
          </div>
          <button type="button" class="lightbox-close" aria-label="关闭" @click="closeInstall">
            ×
          </button>
        </div>

        <p v-if="storageLoading" class="install-hint">正在读取硬盘容量…</p>
        <p v-else-if="storageError" class="install-hint">{{ storageError }}</p>
        <template v-else>
          <div
            v-if="needMb && !anyTargetHasSpace"
            class="install-block"
          >
            <strong>所有可用磁盘空间都不足</strong>
            <p>请先到「下载」页清理旧内容，释放空间后再回来安装。</p>
            <router-link class="install-btn" to="/downloads" @click="closeInstall">
              去管理空间
            </router-link>
          </div>

          <div class="disk-grid">
            <button
              v-for="target in storageTargets"
              :key="target.id"
              type="button"
              class="disk-card"
              :class="{
                active: target.id === selectedTargetId,
                disabled: !targetSelectable(target),
                tight: targetSelectable(target) && !targetHasSpace(target, needMb),
              }"
              :disabled="!targetSelectable(target) || selectingTarget || downloading"
              @click="selectTarget(target.id)"
            >
              <div class="disk-card-top">
                <strong>{{ target.label }}</strong>
                <span>
                  {{
                    !targetSelectable(target)
                      ? "不可用"
                      : targetHasSpace(target, needMb)
                        ? "空间足够"
                        : "空间不足"
                  }}
                </span>
              </div>
              <p class="disk-path">{{ target.install_path }}</p>
              <p class="disk-usage">{{ usageLabel(target) }}</p>
              <div class="disk-bar" aria-hidden="true">
                <span :style="{ width: `${usagePercent(target)}%` }" />
              </div>
              <p class="disk-hint">{{ target.hint }}</p>
            </button>
          </div>

          <p
            v-if="selectedTarget && needMb && !selectedHasSpace"
            class="install-warn"
          >
            当前盘装不下这款游戏。请换一块盘，或先去管理释放空间。
          </p>
        </template>

        <div class="install-dialog-actions">
          <button type="button" class="fav-btn" :disabled="downloading" @click="closeInstall">
            取消
          </button>
          <router-link
            v-if="selectedTarget && !selectedHasSpace"
            class="fav-btn"
            to="/downloads"
            @click="closeInstall"
          >
            去管理空间
          </router-link>
          <button
            type="button"
            class="install-btn"
            :disabled="!canConfirmInstall"
            @click="confirmInstall"
          >
            {{ downloading ? "加入队列中…" : isInstalled ? "确认重装" : "确认安装" }}
          </button>
        </div>
      </div>
    </div>

    <div
      v-if="lightboxOpen && lightboxCurrent"
      class="lightbox"
      role="dialog"
      aria-modal="true"
      aria-label="截图预览"
      @click.self="closeLightbox"
    >
      <div class="lightbox-bar">
        <span class="lightbox-count">
          {{ lightboxIndex + 1 }} / {{ screenshots.length }}
        </span>
        <button type="button" class="lightbox-close" aria-label="关闭" @click="closeLightbox">
          ×
        </button>
      </div>
      <div class="lightbox-stage">
        <button
          v-if="screenshots.length > 1"
          type="button"
          class="lightbox-nav prev"
          aria-label="上一张"
          @click="lightboxPrev"
        >
          ‹
        </button>
        <img
          class="lightbox-image"
          :src="lightboxCurrent.url"
          :alt="lightboxCurrent.caption || game?.title || ''"
        />
        <button
          v-if="screenshots.length > 1"
          type="button"
          class="lightbox-nav next"
          aria-label="下一张"
          @click="lightboxNext"
        >
          ›
        </button>
      </div>
    </div>
  </section>
</template>
