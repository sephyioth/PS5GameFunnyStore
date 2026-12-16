<script setup>
import { computed, nextTick, onActivated, onDeactivated, onMounted, onUnmounted, ref, watch } from "vue";
import { useRouter } from "vue-router";
import GameCard from "../components/GameCard.vue";
import { request } from "../api/http.js";
import { mergeLocalStates } from "../api/localStates.js";

/* keep-alive include 匹配名（App.vue 缓存首页，back 瞬间恢复） */
defineOptions({ name: "HomeView" });

const PAGE_SIZE = 40;
/** 首次只再预拉 1 页，避免默认排序/NAS 探测时连打多页把首屏拖慢 */
const INITIAL_PAGES = 2;
/** 滚动触底时一次追加的页数 */
const PREFETCH_PAGES = 2;
/** 距列表末尾还剩约几页内容时触发预取 */
const PREFETCH_AHEAD_PAGES = 2;
const router = useRouter();

/** 打开游戏详情：同页 SPA，保留首页列表缓存；返回不重拉 */
function openDetail(gameId) {
  router.push({ path: `/games/${gameId}`, state: { back: true } });
}

/** 鼠标悬停高亮：同帧去重，滚动扫过数百卡片时不触发响应式风暴 */
let hoverRaf = 0;
let hoverIndex = -1;
function hoverFocus(index) {
  if (index === hoverIndex) return;
  hoverIndex = index;
  if (hoverRaf) return;
  hoverRaf = requestAnimationFrame(() => {
    hoverRaf = 0;
    focusZone.value = "grid";
    focusIndex.value = hoverIndex;
  });
}

const platforms = ref([]);
/** 平台「全部」时展示的格式并集（PKG / FPKG 等） */
const allFormats = ref([]);
/** 游戏类型（genre）：后端全量，前端单行 + 更多（展开后按页翻，每页最多 3 行） */
const genreGroup = ref(null);
const genreOrder = ref([]);
const genreExpanded = ref(false);
const genreHasOverflow = ref(false);
const genreChipsEl = ref(null);
const genrePage = ref(1);
/** 展开态每页最多 3 行；每页放哪些标签由离屏量宽排行得出 */
const genreRowPages = ref([]);
const GENRE_MAX_ROWS = 3;
const otherTagGroups = ref([]);
const games = ref([]);
const total = ref(0);
const page = ref(1);
const pageCount = ref(0);

/** 默认全部平台；默认按「可下载优先」（本地有安装文件的游戏排前面） */
const platform = ref("");
const selectedFormat = ref("");
const selectedTags = ref({});
/* 默认用发布时间：可下载排序会扫 NAS 路径，首屏极慢 */
const sort = ref("published_at");
const keyword = ref("");

const error = ref("");
const loading = ref(false);
const loadingMore = ref(false);
const focusIndex = ref(0);
const focusZone = ref("grid"); // filter | grid
const sentinel = ref(null);
const searchInput = ref(null);
const filterBar = ref(null);
const filterStuck = ref(false);
const filtersOpen = ref(true);

let searchTimer = null;
let observer = null;
let stuckObserver = null;
let genreResizeObserver = null;
/** 筛选切换时作废进行中的预取，避免旧结果追加到新列表 */
let loadGen = 0;

const FILTERS_OPEN_KEY = "gamefun.filtersOpen";
/** 会话级列表缓存：同一次 WebView 内返回首页不闪空 */
const LIST_CACHE_KEY = "gamefun.home.listCache";
const LIST_CACHE_FIELDS = [
  "id",
  "title",
  "cover_url",
  "has_nas_file",
  "installable",
  "product_code",
  "platform",
  "platform_label",
  "size_mb",
  "size_gb",
  "rating_score",
  "popularity_score",
  "local_installed",
];

function slimGames(list) {
  return (Array.isArray(list) ? list : []).slice(0, PAGE_SIZE * INITIAL_PAGES).map((game) => {
    const out = {};
    for (const key of LIST_CACHE_FIELDS) {
      if (game && game[key] != null && game[key] !== "") out[key] = game[key];
    }
    return out;
  });
}

function applyListSnapshot(cached) {
  if (!cached || !Array.isArray(cached.games) || !cached.games.length) return false;
  games.value = cached.games;
  total.value = Number(cached.total) || cached.games.length;
  page.value = Number(cached.page) || 1;
  pageCount.value = Number(cached.pageCount) || 1;
  return true;
}

function listSnapshot() {
  return {
    games: slimGames(games.value),
    total: total.value,
    page: page.value,
    pageCount: pageCount.value,
    platform: platform.value,
    sort: sort.value,
    savedAt: Date.now(),
  };
}

function readListCache() {
  try {
    const raw = sessionStorage.getItem(LIST_CACHE_KEY);
    if (!raw) return null;
    const data = JSON.parse(raw);
    if (!Array.isArray(data?.games) || !data.games.length) return null;
    return data;
  } catch {
    return null;
  }
}

function writeListCache() {
  if (!games.value.length) return;
  const snapshot = listSnapshot();
  try {
    sessionStorage.setItem(LIST_CACHE_KEY, JSON.stringify(snapshot));
  } catch {
    /* quota / private mode */
  }
  request("/api/client/cache/home-list", {
    method: "PUT",
    silent: true,
    body: JSON.stringify(snapshot),
  }).catch(() => {});
}

function hydrateListCache() {
  return applyListSnapshot(readListCache());
}

async function hydrateDiskListCache() {
  if (games.value.length) return true;
  try {
    const data = await request("/api/client/cache/home-list", { silent: true });
    return applyListSnapshot(data);
  } catch {
    return false;
  }
}

const sortOptions = [
  { id: "ready", label: "可下载" },
  { id: "hot_score", label: "热门" },
  { id: "friends", label: "朋友热度" },
  { id: "pinyin", label: "拼音" },
  { id: "published_at", label: "最新" },
  { id: "updated_at", label: "更新" },
  { id: "random", label: "随机" },
];

const formatTags = computed(() => {
  if (!platform.value) return allFormats.value;
  const current = platforms.value.find((item) => item.id === platform.value);
  return current?.formats || [];
});

const activeTag = computed(
  () => selectedFormat.value || Object.values(selectedTags.value).find(Boolean) || "",
);

/** 请求 /api/games 的标签参数：genre 的 type:: 伪标签走 tags=，命中后端 game_type 过滤 */
const activeTagsParam = computed(() => {
  const codes = Object.values(selectedTags.value).filter(Boolean);
  return codes.length ? codes.join(",") : "";
});

const pageTitle = computed(() => {
  if (!platform.value) return "全部游戏";
  const current = platforms.value.find((item) => item.id === platform.value);
  return current ? `${current.label} 游戏` : "游戏";
});

const resultLabel = computed(() => {
  if (loading.value && !games.value.length) return "加载中…";
  return `${total.value} 款`;
});

const hasMore = computed(() => page.value < pageCount.value);

const orderedGenreTags = computed(() => {
  const byId = new Map((genreGroup.value?.tags || []).map((t) => [t.id, t]));
  return genreOrder.value.map((id) => byId.get(id)).filter(Boolean);
});

/**
 * 展开态只渲染当前页的标签（分页由离屏量宽算好）。
 * 收起态全量渲染，CSS 只露第一行，其余被裁掉。
 */
const visibleGenreTags = computed(() => {
  const all = orderedGenreTags.value;
  if (!genreExpanded.value || !genreRowPages.value.length) return all;
  const idx = Math.min(Math.max(genrePage.value - 1, 0), genreRowPages.value.length - 1);
  const ids = new Set(genreRowPages.value[idx]);
  /* 保持 genreOrder 的顺序，翻页时每页内部顺序稳定 */
  return all.filter((t) => ids.has(t.id));
});

const genrePageCount = computed(() => genreRowPages.value.length || 1);

const activeFilterSummary = computed(() => {
  const parts = [];
  if (platform.value) {
    const current = platforms.value.find((item) => item.id === platform.value);
    parts.push(current?.label || platform.value);
  }
  if (selectedFormat.value) {
    const fmt = formatTags.value.find((t) => t.id === selectedFormat.value);
    parts.push(fmt?.name || selectedFormat.value);
  }
  const genreId = selectedTags.value.genre;
  if (genreId) {
    const tag = (genreGroup.value?.tags || []).find((t) => t.id === genreId);
    parts.push(tag?.name || genreId);
  }
  for (const group of otherTagGroups.value) {
    const tagId = selectedTags.value[group.id];
    if (!tagId) continue;
    const tag = (group.tags || []).find((t) => t.id === tagId);
    parts.push(tag?.name || tagId);
  }
  const sortOpt = sortOptions.find((item) => item.id === sort.value);
  if (sortOpt && sort.value !== "friends" && sort.value !== "ready") parts.push(sortOpt.label);
  return parts;
});

function toggleFilters() {
  filtersOpen.value = !filtersOpen.value;
  try {
    localStorage.setItem(FILTERS_OPEN_KEY, filtersOpen.value ? "1" : "0");
  } catch {
    /* ignore */
  }
}

const gridCols = computed(() => {
  if (typeof window === "undefined") return 5;
  const w = window.innerWidth;
  if (w <= 640) return 2;
  if (w <= 900) return 3;
  if (w <= 1200) return 4;
  return 5;
});

function syncGenreOrder(tags) {
  const ids = (tags || []).map((t) => t.id);
  const prev = genreOrder.value.filter((id) => ids.includes(id));
  const missing = ids.filter((id) => !prev.includes(id));
  genreOrder.value = [...prev, ...missing];
}

function measureGenreOverflow() {
  const root = genreChipsEl.value;
  if (!root || !root.offsetParent) {
    /* 筛选收起（display:none）时不测量，避免把「更多」误判掉 */
    if (!root) genreHasOverflow.value = false;
    return;
  }
  if (genreExpanded.value) {
    genreHasOverflow.value = true;
    return;
  }
  const chips = [...root.querySelectorAll("[data-genre-chip]")];
  if (!chips.length) {
    genreHasOverflow.value = false;
    return;
  }
  const firstTop = chips[0].offsetTop;
  const wraps = chips.some((el) => el.offsetTop > firstTop + 2);
  const tall = root.scrollHeight > root.clientHeight + 4;
  const next = wraps || tall;
  if (next === genreHasOverflow.value) return;
  genreHasOverflow.value = next;
  // 出现「更多」后宽度变化，再测一次
  nextTick(() => {
    const again = [...(genreChipsEl.value?.querySelectorAll("[data-genre-chip]") || [])];
    if (!again.length) return;
    const top = again[0].offsetTop;
    genreHasOverflow.value = again.some((el) => el.offsetTop > top + 2);
  });
}

/**
 * 展开分页：离屏量宽，把「全部」+ 全部类型标签按容器宽度排成行，
 * 每 GENRE_MAX_ROWS 行切一页。展开后只渲染当前页，
 * 避免 800+ 标签一次铺开几十行。翻页控件在 chips 区下方，不占行宽。
 */
function computeGenrePages({ keepPage = false } = {}) {
  const wrap = genreChipsEl.value?.parentElement;
  const tags = orderedGenreTags.value;
  if (!wrap || !wrap.clientWidth || !tags.length) {
    genreRowPages.value = [];
    return;
  }
  const probe = document.createElement("div");
  probe.style.cssText =
    "position:absolute;visibility:hidden;pointer-events:none;left:-9999px;top:0;display:flex;";
  document.body.appendChild(probe);
  const measure = (text) => {
    const btn = document.createElement("button");
    btn.type = "button";
    btn.className = "chip";
    btn.textContent = text;
    probe.appendChild(btn);
    return btn.getBoundingClientRect().width;
  };
  const allWidth = measure("全部");
  const widths = tags.map((tag) => measure(tag.name));
  probe.remove();

  const gap = 8; /* 与 .rail-genre-chips 的 gap 一致 */
  /* 留 6px 余量：字宽取整误差不至于把最后一个标签挤到下一行（导致一页变 4 行） */
  const avail = Math.max(wrap.clientWidth - 6, 120);
  const rows = [];
  let row = [];
  let used = 0;
  const pushItem = (id, w) => {
    if (row.length && used + gap + w > avail) {
      rows.push(row);
      row = [];
      used = 0;
    }
    row.push(id);
    used = row.length === 1 ? w : used + gap + w;
  };
  pushItem("__all__", allWidth);
  tags.forEach((tag, i) => pushItem(tag.id, widths[i]));
  if (row.length) rows.push(row);

  const pages = [];
  for (let i = 0; i < rows.length; i += GENRE_MAX_ROWS) {
    pages.push(rows.slice(i, i + GENRE_MAX_ROWS).flat());
  }
  genreRowPages.value = pages;
  /* 尺寸变化重算时尽量留在原页；首次展开回第一页 */
  genrePage.value = keepPage
    ? Math.min(genrePage.value, pages.length || 1)
    : 1;
}

function toggleGenreMore() {
  genreExpanded.value = !genreExpanded.value;
  genrePage.value = 1;
  genreRowPages.value = [];
  if (genreExpanded.value) computeGenrePages();
  nextTick(() => measureGenreOverflow());
}

function gotoGenrePage(delta) {
  const count = genrePageCount.value;
  const next = Math.min(Math.max(genrePage.value + delta, 1), count);
  if (next === genrePage.value) return;
  genrePage.value = next;
  nextTick(() => measureGenreOverflow());
}

/** 容器尺寸变化：重测溢出；展开态按新宽度重算分页（尽量留在原页） */
let genreMeasureRaf = 0;
function onGenreResize() {
  if (genreMeasureRaf) return;
  genreMeasureRaf = requestAnimationFrame(() => {
    genreMeasureRaf = 0;
    measureGenreOverflow();
    if (genreExpanded.value) computeGenrePages({ keepPage: true });
  });
}

/**
 * 选中标签后，把它挪到首行最后一个（挤掉原末位），收起后仍能看到选中项。
 * 首行成员用离屏量宽算出：展开态 DOM 只有当前页，收起态后续行被裁掉，
 * 两种情况都不能直接信 offsetTop。
 */
function promoteGenreToFirstRow(tagId) {
  const wrap = genreChipsEl.value?.parentElement;
  if (!tagId || !wrap || !wrap.clientWidth) return;
  const tags = orderedGenreTags.value;
  if (!tags.length) return;
  const probe = document.createElement("div");
  probe.style.cssText =
    "position:absolute;visibility:hidden;pointer-events:none;left:-9999px;top:0;display:flex;";
  document.body.appendChild(probe);
  const measure = (text) => {
    const btn = document.createElement("button");
    btn.type = "button";
    btn.className = "chip";
    btn.textContent = text;
    probe.appendChild(btn);
    return btn.getBoundingClientRect().width;
  };
  const allWidth = measure("全部");
  const widths = tags.map((tag) => measure(tag.name));
  probe.remove();

  const gap = 8;
  /* 收起态首行要给「更多」按钮留位，与 CSS padding-right 一致 */
  const avail = Math.max(wrap.clientWidth - 72 - 6, 120);
  const firstRowIds = [];
  let used = allWidth;
  for (let i = 0; i < tags.length; i++) {
    if (used + gap + widths[i] > avail) break;
    firstRowIds.push(tags[i].id);
    used += gap + widths[i];
  }
  if (!firstRowIds.includes(tagId)) {
    const head = firstRowIds.filter((id) => id !== tagId);
    const rest = genreOrder.value.filter((id) => id !== tagId && !head.includes(id));
    if (!head.length) {
      genreOrder.value = [tagId, ...rest];
    } else {
      const kept = head.slice(0, -1);
      const displaced = head[head.length - 1];
      genreOrder.value = [...kept, tagId, displaced, ...rest.filter((id) => id !== displaced)];
    }
  }
  genreExpanded.value = false;
  genrePage.value = 1;
  genreRowPages.value = [];
  nextTick(() => measureGenreOverflow());
}

async function loadFilters() {
  const qs = platform.value
    ? `?platform=${encodeURIComponent(platform.value)}`
    : "";
  const data = await request(`/api/taxonomy${qs}`);
  platforms.value = data.platforms || [];

  const groups = data.tag_groups || [];
  const genre = groups.find((g) => g.id === "genre") || null;
  genreGroup.value = genre && (genre.tags || []).length ? genre : null;
  syncGenreOrder(genreGroup.value?.tags || []);
  genreExpanded.value = false;
  genrePage.value = 1;
  genreRowPages.value = [];

  otherTagGroups.value = groups.filter((group) => {
    if (group.id === "format" || group.id === "genre") return false;
    const tags = group.tags || [];
    if (!tags.length) return false;
    if (tags.length === 1 && tags[0].name === group.name) return false;
    return true;
  });

  const fromGroup = groups.find((g) => g.id === "format");
  const formatList = fromGroup?.tags || [];
  if (!platform.value) {
    allFormats.value = formatList;
  } else {
    const idx = platforms.value.findIndex((p) => p.id === platform.value);
    if (idx >= 0) {
      platforms.value[idx] = {
        ...platforms.value[idx],
        formats: formatList.length ? formatList : platforms.value[idx].formats || [],
      };
    }
  }
  // 切换平台后，若当前格式不在可选列表中则清空
  if (selectedFormat.value && !formatTags.value.some((t) => t.id === selectedFormat.value)) {
    selectedFormat.value = "";
  }
  // 类型等：只保留仍可见组里、且仍可选的标签
  const nextTags = {};
  if (genreGroup.value) {
    const picked = selectedTags.value.genre;
    if (picked && (genreGroup.value.tags || []).some((t) => t.id === picked)) {
      nextTags.genre = picked;
    }
  }
  for (const group of otherTagGroups.value) {
    const picked = selectedTags.value[group.id];
    if (picked && (group.tags || []).some((t) => t.id === picked)) {
      nextTags[group.id] = picked;
    }
  }
  selectedTags.value = nextTags;

  await nextTick();
  measureGenreOverflow();
  if (nextTags.genre) promoteGenreToFirstRow(nextTags.genre);
}

function buildGamesQuery(targetPage) {
  const params = new URLSearchParams({
    sort: sort.value,
    page: String(targetPage),
    page_size: String(PAGE_SIZE),
  });
  if (platform.value) params.set("platform", platform.value);
  if (activeTag.value) params.set("tag", activeTag.value);
  if (activeTagsParam.value) params.set("tags", activeTagsParam.value);
  const q = keyword.value.trim();
  if (q) params.set("q", q);
  return params;
}

async function requestPage(targetPage) {
  const data = await request(`/api/games?${buildGamesQuery(targetPage)}`);
  return {
    games: data.games || [],
    total: Number(data.total) || 0,
    pageCount: Number(data.page_count) || 0,
    page: Number(data.page) || targetPage,
  };
}

function applyPageMeta(result) {
  total.value = result.total;
  pageCount.value = result.pageCount;
  page.value = result.page;
}

function appendGames(batch) {
  const seen = new Set(games.value.map((g) => g.id));
  games.value = [...games.value, ...batch.filter((g) => !seen.has(g.id))];
}

async function fetchPage(targetPage, { append }) {
  const result = await requestPage(targetPage);
  applyPageMeta(result);
  if (append) appendGames(result.games);
  else {
    games.value = result.games;
    focusIndex.value = 0;
  }
  /* 列表就绪后补本机三态（已安装/下载中/暂停），失败不打断浏览 */
  mergeLocalStates(games).catch(() => {});
}

/** 并行拉取 [fromPage, toPage]，按页序追加，避免滚动时才一张张补 */
async function fetchPagesRange(fromPage, toPage, gen) {
  if (fromPage > toPage) return;
  const targets = [];
  for (let p = fromPage; p <= toPage; p++) {
    if (pageCount.value && p > pageCount.value) break;
    targets.push(p);
  }
  if (!targets.length) return;

  loadingMore.value = true;
  try {
    const results = await Promise.all(targets.map((p) => requestPage(p)));
    if (gen !== loadGen) return;
    const last = results[results.length - 1];
    applyPageMeta(last);
    for (const result of results) appendGames(result.games);
  } finally {
    if (gen === loadGen) loadingMore.value = false;
  }
}

async function loadFirst() {
  const gen = ++loadGen;
  loading.value = true;
  loadingMore.value = false;
  error.value = "";
  /* 有旧列表时先保留画面，等新数据到了再整表替换，避免闪「正在加载封面」 */
  try {
    await fetchPage(1, { append: false });
    if (gen !== loadGen) return;
    writeListCache();
  } catch (err) {
    if (gen !== loadGen) return;
    const code = err?.payload?.error || err?.message || "";
    error.value =
      code === "request_timeout" || code === "api_unavailable"
        ? "游戏列表请求失败（上游超时）。多半是 NAS :31019 列表过慢，不是登录问题"
        : code === "license_missing"
          ? "尚未登录，请先绑定 Token"
          : "商店接口暂不可用";
    if (!games.value.length) {
      total.value = 0;
      pageCount.value = 0;
    }
    return;
  } finally {
    if (gen === loadGen) loading.value = false;
    await nextTick();
    /* 仅短列表时校正焦点；有缓存长列表时别打断滚动位置 */
    if (gen === loadGen && focusZone.value === "grid" && games.value.length && games.value.length <= PAGE_SIZE) {
      scrollFocusIntoView();
    }
  }

  /* 首屏出来后立刻补齐缓存页，滑到第二屏时已有后续数据 */
  const cacheUntil = Math.min(INITIAL_PAGES, pageCount.value || INITIAL_PAGES);
  if (cacheUntil > 1) {
    try {
      await fetchPagesRange(2, cacheUntil, gen);
      if (gen === loadGen) writeListCache();
    } catch {
      if (gen === loadGen) error.value = "加载更多失败";
    }
  }
}

async function loadMore() {
  if (loading.value || loadingMore.value || !hasMore.value) return;
  const gen = loadGen;
  const from = page.value + 1;
  const to = Math.min(page.value + PREFETCH_PAGES, pageCount.value || page.value + PREFETCH_PAGES);
  try {
    await fetchPagesRange(from, to, gen);
  } catch {
    if (gen === loadGen) error.value = "加载更多失败";
  }
}

function selectPlatform(code) {
  if (platform.value === code) return;
  platform.value = code;
  selectedFormat.value = "";
  selectedTags.value = {};
}

function selectFormat(tagCode) {
  selectedTags.value = {};
  selectedFormat.value = selectedFormat.value === tagCode ? "" : tagCode;
}

function selectOtherTag(groupCode, tagCode) {
  selectedFormat.value = "";
  const next = selectedTags.value[groupCode] === tagCode ? "" : tagCode;
  selectedTags.value = {
    ...selectedTags.value,
    [groupCode]: next,
  };
  if (groupCode === "genre" && next) {
    nextTick(() => promoteGenreToFirstRow(next));
  }
}

function selectGenreTag(tagCode) {
  selectOtherTag("genre", tagCode);
}

function scheduleSearch() {
  if (searchTimer) clearTimeout(searchTimer);
  searchTimer = setTimeout(() => loadFirst(), 280);
}

function clearSearch() {
  keyword.value = "";
  loadFirst();
}

let scrollRaf = 0;
let lastKeyNav = 0;

function scrollFocusIntoView() {
  const id = games.value[focusIndex.value]?.id;
  if (id == null) return;
  if (scrollRaf) return; // rAF 合帧：连按方向键只做一次 DOM 查询 + 滚动
  scrollRaf = requestAnimationFrame(() => {
    scrollRaf = 0;
    const el = document.querySelector(`.game-tile[data-game-id="${id}"]`);
    if (!el) return;
    const now = performance.now();
    const continuous = now - lastKeyNav < 120; // 连续输入：瞬时跟随，不堆动画
    if (continuous) {
      lastKeyNav = now;
      el.scrollIntoView({ block: "nearest", behavior: "auto" });
    } else {
      lastKeyNav = now;
      el.scrollIntoView({ block: "nearest", behavior: "smooth" });
    }
  });
}

function moveGrid(dx, dy) {
  if (!games.value.length) return;
  const cols = gridCols.value;
  const rows = Math.ceil(games.value.length / cols);
  let row = Math.floor(focusIndex.value / cols);
  let col = focusIndex.value % cols;
  col = Math.min(Math.max(col + dx, 0), cols - 1);
  row = Math.min(Math.max(row + dy, 0), rows - 1);
  let next = row * cols + col;
  if (next >= games.value.length) next = games.value.length - 1;
  focusIndex.value = next;
  scrollFocusIntoView();
  const ahead = cols * Math.max(2, Math.ceil((PAGE_SIZE * PREFETCH_AHEAD_PAGES) / cols));
  if (next >= games.value.length - ahead) loadMore();
}

function onKeydown(event) {
  const tag = (event.target?.tagName || "").toLowerCase();
  if (tag === "input" || tag === "textarea" || event.target?.isContentEditable) {
    if (event.key === "Escape") event.target.blur();
    return;
  }

  if (focusZone.value === "filter") {
    if (event.key === "ArrowDown" || event.key === "Escape") {
      event.preventDefault();
      focusZone.value = "grid";
      scrollFocusIntoView();
    }
    return;
  }

  if (!games.value.length) return;
  const key = event.key;
  if (key === "ArrowLeft") {
    event.preventDefault();
    moveGrid(-1, 0);
  } else if (key === "ArrowRight") {
    event.preventDefault();
    moveGrid(1, 0);
  } else if (key === "ArrowDown") {
    event.preventDefault();
    moveGrid(0, 1);
  } else if (key === "ArrowUp") {
    event.preventDefault();
    if (focusIndex.value < gridCols.value) {
      focusZone.value = "filter";
      if (!filtersOpen.value) {
        filtersOpen.value = true;
        try {
          localStorage.setItem(FILTERS_OPEN_KEY, "1");
        } catch {
          /* ignore */
        }
      }
      nextTick(() => {
        document.querySelector(".filter-rail .chip.active, .filter-rail .chip")?.focus();
      });
      return;
    }
    moveGrid(0, -1);
  } else if (key === "Enter" || key === " ") {
    event.preventDefault();
    const game = games.value[focusIndex.value];
    if (game) openDetail(game.id);
  } else if (key === "/" && !event.metaKey && !event.ctrlKey) {
    event.preventDefault();
    searchInput.value?.focus();
  }
}

function setupObserver() {
  if (observer) observer.disconnect();
  if (!sentinel.value) return;
  observer = new IntersectionObserver(
    (entries) => {
      if (entries.some((e) => e.isIntersecting)) loadMore();
    },
    /* 提前约两屏触发预取，配合 PREFETCH_PAGES 保持缓存余量 */
    { root: null, rootMargin: "1400px 0px", threshold: 0 },
  );
  observer.observe(sentinel.value);
}

function setupStuckObserver() {
  if (stuckObserver) stuckObserver.disconnect();
  if (!filterBar.value) return;
  // 用哨兵：筛选条顶部越过顶栏后加阴影，表示已悬浮
  const probe = document.createElement("div");
  probe.className = "filter-sticky-probe";
  probe.setAttribute("aria-hidden", "true");
  filterBar.value.parentElement?.insertBefore(probe, filterBar.value);
  stuckObserver = new IntersectionObserver(
    ([entry]) => {
      filterStuck.value = !entry.isIntersecting;
    },
    { root: null, rootMargin: `-${56}px 0px 0px 0px`, threshold: 0 },
  );
  stuckObserver.observe(probe);
}

function onServerUpdated() {
  loadFilters().catch(() => {});
  loadFirst();
}

/* 下拉（滚回顶部）时自动展开筛选，方便快速改条件 */
let scrollToTopRaf = 0;

function onWindowScroll() {
  if (scrollToTopRaf) return;
  scrollToTopRaf = requestAnimationFrame(() => {
    scrollToTopRaf = 0;
    if (window.scrollY <= 2 && !filtersOpen.value) {
      filtersOpen.value = true;
      try {
        localStorage.setItem(FILTERS_OPEN_KEY, "1");
      } catch {
        /* ignore */
      }
      nextTick(measureGenreOverflow);
    }
  });
}

onMounted(async () => {
  window.addEventListener("keydown", onKeydown);
  window.addEventListener("gamefun:server-updated", onServerUpdated);
  window.addEventListener("scroll", onWindowScroll, { passive: true });
  try {
    const saved = localStorage.getItem(FILTERS_OPEN_KEY);
    if (saved === "0") filtersOpen.value = false;
    if (saved === "1") filtersOpen.value = true;
  } catch {
    /* ignore */
  }
  /* 先打线上接口；仅在线成功后再写缓存。离线由 App 跳 /offline，这里不再用缓存顶替商店页 */
  try {
    await loadFilters();
  } catch {
    /* App 的 api-unreachable 会切离线页；此处不 hydrate 缓存列表 */
    return;
  }
  await loadFirst();
  if (!games.value.length && error.value) return;
  await nextTick();
  setupObserver();
  setupStuckObserver();
  if (typeof ResizeObserver !== "undefined") {
    genreResizeObserver = new ResizeObserver(() => onGenreResize());
    if (genreChipsEl.value) genreResizeObserver.observe(genreChipsEl.value);
    else {
      await nextTick();
      if (genreChipsEl.value) genreResizeObserver.observe(genreChipsEl.value);
    }
  } else {
    window.addEventListener("resize", onGenreResize);
  }
});

/* —— keep-alive 滚动恢复：离开时记位置，回来时原位呈现（back 不丢列表） —— */
let savedScrollY = 0;

onDeactivated(() => {
  savedScrollY = window.scrollY;
  window.removeEventListener("keydown", onKeydown);
  window.removeEventListener("scroll", onWindowScroll);
});

onActivated(() => {
  window.addEventListener("keydown", onKeydown);
  window.addEventListener("scroll", onWindowScroll, { passive: true });
  requestAnimationFrame(() => {
    window.scrollTo(0, savedScrollY);
  });
  /* 从详情/下载页返回：本机状态可能已变（刚点下载/装完），强制刷新三态 */
  mergeLocalStates(games, { force: true }).catch(() => {});
});

onUnmounted(() => {
  window.removeEventListener("keydown", onKeydown);
  window.removeEventListener("gamefun:server-updated", onServerUpdated);
  window.removeEventListener("scroll", onWindowScroll);
  window.removeEventListener("resize", onGenreResize);
  if (genreMeasureRaf) cancelAnimationFrame(genreMeasureRaf);
  if (searchTimer) clearTimeout(searchTimer);
  if (observer) observer.disconnect();
  if (stuckObserver) stuckObserver.disconnect();
  if (genreResizeObserver) genreResizeObserver.disconnect();
  document.querySelector(".filter-sticky-probe")?.remove();
});

watch(genreChipsEl, (el, prev) => {
  if (!genreResizeObserver) return;
  if (prev) genreResizeObserver.unobserve(prev);
  if (el) {
    genreResizeObserver.observe(el);
    nextTick(measureGenreOverflow);
  }
});

watch(platform, async () => {
  try {
    await loadFilters();
  } catch {
    /* keep */
  }
});

watch([platform, selectedFormat, selectedTags, sort], () => loadFirst(), { deep: true });

watch(sentinel, () => nextTick(setupObserver));

watch(filtersOpen, (open) => {
  if (open) nextTick(measureGenreOverflow);
});
</script>

<template>
  <section class="store" id="browse">
    <div
      ref="filterBar"
      class="filter-sticky"
      :class="{ active: focusZone === 'filter', 'is-stuck': filterStuck }"
    >
      <div class="filter-sticky-inner">
        <div class="filter-top">
          <div class="filter-heading">
            <h1 class="store-heading">{{ pageTitle }}</h1>
            <span class="store-count">{{ resultLabel }}</span>
            <div class="search-box">
              <svg class="search-icon" viewBox="0 0 24 24" aria-hidden="true">
                <circle cx="11" cy="11" r="7" fill="none" stroke="currentColor" stroke-width="2" />
                <path
                  d="M16.5 16.5L21 21"
                  stroke="currentColor"
                  stroke-width="2"
                  stroke-linecap="round"
                />
              </svg>
              <input
                ref="searchInput"
                v-model="keyword"
                class="search-input"
                type="search"
                placeholder="按游戏名称搜索"
                enterkeyhint="search"
                @input="scheduleSearch"
                @keydown.enter.prevent="loadFirst"
                @focus="focusZone = 'filter'"
              />
              <button
                v-if="keyword"
                type="button"
                class="search-clear"
                aria-label="清除搜索"
                @click="clearSearch"
              >
                ×
              </button>
            </div>
            <button
              type="button"
              class="filter-toggle filter-toggle--inline"
              :aria-expanded="filtersOpen"
              :aria-label="filtersOpen ? '收起筛选' : '展开筛选'"
              @click="toggleFilters"
              @focus="focusZone = 'filter'"
            >
              <span>筛选</span>
              <svg
                class="filter-toggle-chevron"
                :class="{ open: filtersOpen }"
                viewBox="0 0 24 24"
                aria-hidden="true"
              >
                <path
                  d="M6 9l6 6 6-6"
                  fill="none"
                  stroke="currentColor"
                  stroke-width="2"
                  stroke-linecap="round"
                  stroke-linejoin="round"
                />
              </svg>
            </button>
          </div>        </div>

        <div
          v-if="!filtersOpen && activeFilterSummary.length"
          class="filter-summary"
          @click="toggleFilters"
        >
          <span
            v-for="(label, idx) in activeFilterSummary"
            :key="`${label}-${idx}`"
            class="filter-summary-chip"
          >
            {{ label }}
          </span>
        </div>

        <div v-show="filtersOpen" class="filter-body" id="filter-body">
          <div class="filter-rail">
            <span class="rail-label">平台</span>
            <div class="rail-scroll" role="listbox" aria-label="平台">
              <button
                class="chip"
                type="button"
                :class="{ active: platform === '' }"
                @click="selectPlatform('')"
                @focus="focusZone = 'filter'"
              >
                全部
              </button>
              <button
                v-for="item in platforms"
                :key="item.id"
                class="chip"
                type="button"
                :class="{ active: platform === item.id }"
                @click="selectPlatform(item.id)"
                @focus="focusZone = 'filter'"
              >
                {{ item.label }}
              </button>
            </div>
          </div>

          <div class="filter-rail">
            <span class="rail-label">格式</span>
            <div class="rail-scroll" aria-label="资源格式">
              <button
                class="chip"
                type="button"
                :class="{ active: selectedFormat === '' }"
                @click="selectFormat('')"
                @focus="focusZone = 'filter'"
              >
                全部
              </button>
              <button
                v-for="tag in formatTags"
                :key="tag.id"
                class="chip"
                type="button"
                :class="{ active: selectedFormat === tag.id }"
                @click="selectFormat(tag.id)"
                @focus="focusZone = 'filter'"
              >
                {{ tag.name }}
              </button>
            </div>
          </div>

          <div v-if="genreGroup" class="filter-rail filter-rail--genre">
            <span class="rail-label">{{ genreGroup.name }}</span>
            <div
              class="rail-genre"
              :class="{ expanded: genreExpanded, 'has-more': genreHasOverflow || genreExpanded }"
            >
              <div ref="genreChipsEl" class="rail-genre-chips" :aria-label="genreGroup.name">
                <button
                  v-if="!genreExpanded || genrePage === 1"
                  class="chip"
                  type="button"
                  :class="{ active: !selectedTags.genre }"
                  @click="selectGenreTag('')"
                  @focus="focusZone = 'filter'"
                >
                  全部
                </button>
                <button
                  v-for="tag in visibleGenreTags"
                  :key="tag.id"
                  class="chip"
                  type="button"
                  :data-genre-chip="tag.id"
                  :class="{ active: selectedTags.genre === tag.id }"
                  @click="selectGenreTag(tag.id)"
                  @focus="focusZone = 'filter'"
                >
                  {{ tag.name }}
                </button>
              </div>
              <div v-if="genreHasOverflow || genreExpanded" class="rail-genre-tools">
                <template v-if="genreExpanded && genrePageCount > 1">
                  <button
                    class="chip chip-page"
                    type="button"
                    :disabled="genrePage <= 1"
                    aria-label="类型上一页"
                    @click="gotoGenrePage(-1)"
                    @focus="focusZone = 'filter'"
                  >
                    ‹
                  </button>
                  <span class="rail-genre-page-num">{{ genrePage }} / {{ genrePageCount }}</span>
                  <button
                    class="chip chip-page"
                    type="button"
                    :disabled="genrePage >= genrePageCount"
                    aria-label="类型下一页"
                    @click="gotoGenrePage(1)"
                    @focus="focusZone = 'filter'"
                  >
                    ›
                  </button>
                </template>
                <button
                  class="chip chip-more"
                  type="button"
                  :aria-expanded="genreExpanded"
                  @click="toggleGenreMore"
                  @focus="focusZone = 'filter'"
                >
                  {{ genreExpanded ? "收起" : "更多" }}
                </button>
              </div>
            </div>
          </div>

          <div v-for="group in otherTagGroups" :key="group.id" class="filter-rail">
            <span class="rail-label">{{ group.name }}</span>
            <div class="rail-scroll" :aria-label="group.name">
              <button
                class="chip"
                type="button"
                :class="{ active: !selectedTags[group.id] }"
                @click="selectOtherTag(group.id, '')"
                @focus="focusZone = 'filter'"
              >
                全部
              </button>
              <button
                v-for="tag in group.tags || []"
                :key="tag.id"
                class="chip"
                type="button"
                :class="{ active: selectedTags[group.id] === tag.id }"
                @click="selectOtherTag(group.id, tag.id)"
                @focus="focusZone = 'filter'"
              >
                {{ tag.name }}
              </button>
            </div>
          </div>

          <div class="filter-rail">
            <span class="rail-label">排序</span>
            <div class="rail-scroll" aria-label="排序">
              <button
                v-for="item in sortOptions"
                :key="item.id"
                class="chip"
                type="button"
                :class="{ active: sort === item.id }"
                @click="sort = item.id"
                @focus="focusZone = 'filter'"
              >
                {{ item.label }}
              </button>
            </div>
          </div>
        </div>
      </div>
    </div>

    <div class="store-body">
      <p v-if="error && !games.length" class="store-msg">{{ error }}</p>

      <div v-if="loading && !games.length" class="store-loading" role="status" aria-live="polite">
        <svg class="store-spinner" viewBox="0 0 50 50" aria-hidden="true">
          <circle class="store-spinner-track" cx="25" cy="25" r="20" />
          <circle class="store-spinner-path" cx="25" cy="25" r="20" />
        </svg>
        <p>正在加载…</p>
      </div>

      <p v-else-if="!loading && !games.length && !error" class="store-msg">当前筛选下没有游戏</p>

      <div v-else-if="games.length" class="tile-grid-wrap">
        <p v-if="error" class="store-msg soft">{{ error }}</p>
        <div class="tile-grid" :class="{ 'is-refreshing': loading }">
          <GameCard
            v-for="(game, index) in games"
            :key="game.id"
            :game="game"
            :focused="focusZone === 'grid' && index === focusIndex"
            @mouseenter="hoverFocus(index)"
          />
        </div>
      </div>

      <div ref="sentinel" class="scroll-sentinel" aria-hidden="true" />
      <div v-if="loading && games.length" class="store-loading store-loading--more" role="status" aria-live="polite">
        <svg class="store-spinner store-spinner--sm" viewBox="0 0 50 50" aria-hidden="true">
          <circle class="store-spinner-track" cx="25" cy="25" r="20" />
          <circle class="store-spinner-path" cx="25" cy="25" r="20" />
        </svg>
        <p>正在加载…</p>
      </div>
      <div v-else-if="loadingMore" class="store-loading store-loading--more" role="status" aria-live="polite">
        <svg class="store-spinner store-spinner--sm" viewBox="0 0 50 50" aria-hidden="true">
          <circle class="store-spinner-track" cx="25" cy="25" r="20" />
          <circle class="store-spinner-path" cx="25" cy="25" r="20" />
        </svg>
        <p>加载更多…</p>
      </div>
      <p v-else-if="games.length && !hasMore && !loading" class="store-msg soft">已全部加载</p>
    </div>
  </section>
</template>
