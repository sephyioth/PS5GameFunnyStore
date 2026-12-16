<script setup>
import { computed, onMounted, onUnmounted, ref, shallowRef, watch } from "vue";
import { useRoute, useRouter } from "vue-router";
import { onApiUnreachable, request } from "./api/http.js";
import { probeUpstream } from "./api/serverConfig.js";
import LoginGate from "./components/LoginGate.vue";
import UserMenu from "./components/UserMenu.vue";
import { isPs5Runtime } from "./runtime.js";
import HomeView from "./views/HomeView.vue";
import FavoritesView from "./views/FavoritesView.vue";
import WishlistView from "./views/WishlistView.vue";
import GameDetailView from "./views/GameDetailView.vue";
import NotificationsView from "./views/NotificationsView.vue";
import DownloadsView from "./views/DownloadsView.vue";

const route = useRoute();
const router = useRouter();
const unread = ref(0);
const activeDownloads = ref(0);
const bootReady = ref(false);
const bootChecking = ref(true);
let timer = null;
let stopUnreachable = null;
let dismissedUntil = 0;
let bootWatchdog = 0;

const isOfflineRoute = computed(() => route.path === "/offline");

/** 列表页组件：详情以 Tab 叠层打开时仍挂载在底下，滚动位置不丢 */
const LIST_VIEWS = {
  "/": HomeView,
  "/favorites": FavoritesView,
  "/wishlists": WishlistView,
};
const OTHER_VIEWS = {
  "/notifications": NotificationsView,
  "/downloads": DownloadsView,
};

const isDetailRoute = computed(() => route.meta?.overlay === true || route.path.startsWith("/games/"));
const lastListPath = ref("/");
const listComponent = shallowRef(HomeView);
const listSession = ref(false);

watch(
  () => route.path,
  (path) => {
    if (LIST_VIEWS[path]) {
      lastListPath.value = path;
      listComponent.value = LIST_VIEWS[path];
      listSession.value = true;
    }
  },
  { immediate: true },
);

const showListLayer = computed(
  () => !!LIST_VIEWS[route.path] || (isDetailRoute.value && listSession.value),
);
const otherComponent = computed(() => (isDetailRoute.value ? null : OTHER_VIEWS[route.path] || null));

const listTabLabel = computed(() => {
  if (lastListPath.value === "/favorites") return "收藏";
  if (lastListPath.value === "/wishlists") return "心愿单";
  return "列表";
});

function closeDetailTab() {
  if (window.history.state?.back || window.history.length > 1) {
    router.back();
    return;
  }
  router.replace(lastListPath.value || "/");
}

watch(isDetailRoute, (open) => {
  /* 叠层打开时锁住底层列表滚动，关闭后 scrollY 仍在 */
  document.body.style.overflow = open ? "hidden" : "";
});

async function refreshSummary() {
  if (!bootReady.value || isOfflineRoute.value) return;
  try {
    const data = await request("/api/client/inbox/summary", {
      silent: true,
      timeoutMs: 3000,
    });
    unread.value = Number(data.notifications_unread) || 0;
    activeDownloads.value = Number(data.downloads_active) || 0;
  } catch {
    /* 顶栏徽章失败不打断浏览 */
  }
}

function goOfflineSettings(force = false) {
  if (!force && Date.now() < dismissedUntil) return;
  // 立刻关掉商店壳，避免 keep-alive / 磁盘缓存列表继续露出来
  bootReady.value = false;
  bootChecking.value = false;
  if (bootWatchdog) {
    window.clearTimeout(bootWatchdog);
    bootWatchdog = 0;
  }
  if (route.path === "/offline") return;
  dismissedUntil = Date.now() + 5_000;
  router.replace("/offline");
}

async function checkUpstreamReachability() {
  const probe = await probeUpstream({ timeoutMs: 2500 });
  if (!probe.ok) {
    goOfflineSettings(true);
    return false;
  }
  return true;
}

async function checkBootstrap() {
  bootChecking.value = true;
  bootReady.value = false;
  // 墙钟兜底：PS5 WebView 上 fetch abort 不可靠时，仍要进 offline，避免一直「正在启动」白屏
  if (bootWatchdog) window.clearTimeout(bootWatchdog);
  bootWatchdog = window.setTimeout(() => {
    if (!bootReady.value && route.path !== "/offline") {
      goOfflineSettings(true);
    }
  }, 3500);

  try {
    const data = await request("/api/client/bootstrap", {
      silent: true,
      timeoutMs: 2500,
    });
    // 已配置服务器地址：先探活；不通只显示离线页
    if (data.configured || data.api_origin || data.ready) {
      const ok = await checkUpstreamReachability();
      if (!ok) return;
    }
    bootReady.value = !!data.ready;
  } catch {
    goOfflineSettings(true);
    return;
  } finally {
    bootChecking.value = false;
    if (bootWatchdog) {
      window.clearTimeout(bootWatchdog);
      bootWatchdog = 0;
    }
  }
}

function onLoginReady() {
  checkUpstreamReachability().then((ok) => {
    if (!ok) return;
    bootReady.value = true;
    refreshSummary();
  });
}

function onServerUpdated(event) {
  dismissedUntil = 0;
  const loginRequired = !!event?.detail?.loginRequired;
  // 重新跑 bootstrap：有登录态才进商店，否则落到 LoginGate（与正常启动一致）
  checkUpstreamReachability().then((ok) => {
    if (!ok) return;
    if (loginRequired) {
      bootReady.value = false;
      bootChecking.value = false;
      if (route.path === "/offline") router.replace("/");
      return;
    }
    checkBootstrap().finally(() => {
      if (route.path === "/offline") router.replace("/");
    });
  });
}

function openSettings() {
  router.push("/offline");
}

function tryFullscreen() {
  if (!isPs5Runtime()) return;
  const el = document.documentElement;
  if (!el?.requestFullscreen) return;
  el.requestFullscreen().catch(() => {
    /* 系统 WebView 可能禁止，忽略 */
  });
}

onMounted(() => {
  checkBootstrap();
  tryFullscreen();
  timer = window.setInterval(refreshSummary, 15000);
  // 仅健康探活失败才进离线页；单接口超时（如 /api/games 卡 NAS）不应整站踢回 offline
  stopUnreachable = onApiUnreachable(() => {
    checkUpstreamReachability();
  });
  window.addEventListener("gamefun:server-updated", onServerUpdated);
});
onUnmounted(() => {
  if (timer) window.clearInterval(timer);
  if (bootWatchdog) window.clearTimeout(bootWatchdog);
  if (stopUnreachable) stopUnreachable();
  window.removeEventListener("gamefun:server-updated", onServerUpdated);
  document.body.style.overflow = "";
});
watch(
  () => route.path,
  async (path, prev) => {
    // 从离线页返回商店前必须再探活，避免带着缓存列表“假装在线”
    if (prev === "/offline" && path !== "/offline") {
      const ok = await checkUpstreamReachability();
      if (!ok) return;
    }
    if (!isOfflineRoute.value) refreshSummary();
  },
);
</script>

<template>
  <!-- 离线：只显示连接页，不挂载商店壳（避免缓存列表残留） -->
  <router-view v-if="isOfflineRoute" />

  <LoginGate v-else-if="!bootChecking && !bootReady" @ready="onLoginReady" />

  <div v-else-if="bootReady && !isOfflineRoute" class="shell">
    <div class="ps-glow" aria-hidden="true" />
    <header class="store-topbar">
      <div class="store-topbar-inner">
        <router-link to="/" class="store-brand" aria-label="GameFun Store">
          <img class="store-brand-icon" src="/icon.png" alt="" width="36" height="36" />
          <span class="store-brand-text">
            <span class="store-brand-title">
              <span class="store-brand-name">GameFun</span>
              <span class="store-brand-sub">Store</span>
            </span>
            <span class="store-brand-tagline">个人数字游戏库</span>
          </span>
        </router-link>
        <nav class="store-nav" aria-label="商店">
          <router-link class="store-nav-link" to="/" exact-active-class="active">最新</router-link>
          <router-link class="store-nav-link" to="/favorites" active-class="active">我的收藏</router-link>
          <router-link class="store-nav-link" to="/wishlists" active-class="active">我的心愿单</router-link>
        </nav>
        <div class="topbar-actions">
          <router-link
            class="topbar-action"
            to="/notifications"
            active-class="active"
            title="消息通知"
            aria-label="消息通知"
          >
            <svg class="topbar-icon" viewBox="0 0 24 24" aria-hidden="true">
              <path
                d="M12 3a6 6 0 0 0-6 6v2.2c0 .7-.2 1.4-.6 2L4.2 15.5c-.5.7 0 1.7.9 1.7h13.8c.9 0 1.4-1 .9-1.7L18.6 13.2c-.4-.6-.6-1.3-.6-2V9a6 6 0 0 0-6-6Z"
                fill="none"
                stroke="currentColor"
                stroke-width="1.8"
                stroke-linejoin="round"
              />
              <path
                d="M10 18.5a2.2 2.2 0 0 0 4 0"
                fill="none"
                stroke="currentColor"
                stroke-width="1.8"
                stroke-linecap="round"
              />
            </svg>
            <span v-if="unread" class="topbar-badge">{{ unread > 99 ? "99+" : unread }}</span>
          </router-link>
          <router-link
            class="topbar-action"
            to="/downloads"
            active-class="active"
            title="下载队列"
            aria-label="下载队列"
          >
            <svg class="topbar-icon" viewBox="0 0 24 24" aria-hidden="true">
              <path
                d="M12 4v10"
                fill="none"
                stroke="currentColor"
                stroke-width="1.8"
                stroke-linecap="round"
              />
              <path
                d="M8.5 11.5 12 15l3.5-3.5"
                fill="none"
                stroke="currentColor"
                stroke-width="1.8"
                stroke-linecap="round"
                stroke-linejoin="round"
              />
              <path
                d="M5 18h14"
                fill="none"
                stroke="currentColor"
                stroke-width="1.8"
                stroke-linecap="round"
              />
            </svg>
            <span v-if="activeDownloads" class="topbar-badge">
              {{ activeDownloads > 99 ? "99+" : activeDownloads }}
            </span>
          </router-link>
          <button
            type="button"
            class="topbar-action"
            title="连接设置"
            aria-label="连接设置"
            @click="openSettings"
          >
            <svg class="topbar-icon" viewBox="0 0 24 24" aria-hidden="true">
              <path
                d="M9.8 3.6h4.4l.7 2.4 2.1-.8 2.2 2.2-.8 2.1 2.4.7v4.4l-2.4.7.8 2.1-2.2 2.2-2.1-.8-.7 2.4H9.8l-.7-2.4-2.1.8-2.2-2.2.8-2.1L3.2 13.2V8.8l2.4-.7-.8-2.1 2.2-2.2 2.1.8.7-2.4Z"
                fill="none"
                stroke="currentColor"
                stroke-width="1.8"
                stroke-linejoin="round"
              />
              <circle
                cx="12"
                cy="12"
                r="2.5"
                fill="none"
                stroke="currentColor"
                stroke-width="1.8"
              />
            </svg>
          </button>
          <UserMenu />
        </div>
      </div>
    </header>
    <!-- 列表保持挂载；详情用 Tab 叠层盖住，返回时仍在原滚动位置 -->
    <keep-alive include="HomeView,FavoritesView,WishlistView">
      <component
        :is="listComponent"
        v-if="showListLayer"
        :key="lastListPath"
      />
    </keep-alive>

    <component :is="otherComponent" v-if="otherComponent" />

    <div
      v-if="isDetailRoute"
      class="detail-tab-layer"
      role="dialog"
      aria-modal="true"
      aria-label="游戏详情"
    >
      <div class="detail-tab-bar" role="tablist" aria-label="页面切换">
        <button
          v-if="listSession"
          type="button"
          class="detail-tab"
          role="tab"
          aria-selected="false"
          @click="closeDetailTab"
        >
          {{ listTabLabel }}
        </button>
        <span class="detail-tab active" role="tab" aria-selected="true">详情</span>
        <button
          type="button"
          class="detail-tab-close"
          aria-label="关闭详情"
          title="关闭"
          @click="closeDetailTab"
        >
          ×
        </button>
      </div>
      <div class="detail-tab-scroll">
        <GameDetailView />
      </div>
    </div>
  </div>

  <div v-else class="boot-splash">
    <p>正在启动…</p>
    <button type="button" class="boot-offline-link" @click="goOfflineSettings(true)">
      连接不上？设置服务器
    </button>
  </div>
</template>

<style scoped>
.boot-splash {
  min-height: 100vh;
  display: grid;
  place-content: center;
  gap: 16px;
  justify-items: center;
  color: rgba(255, 255, 255, 0.6);
  background: #070b14;
}

.boot-offline-link {
  border: 1px solid rgba(255, 255, 255, 0.2);
  background: transparent;
  color: #9ec5ff;
  border-radius: 10px;
  padding: 10px 16px;
  font: inherit;
  cursor: pointer;
}

.detail-tab-layer {
  position: fixed;
  left: 0;
  right: 0;
  top: var(--topbar-h, 64px);
  bottom: 0;
  z-index: 45;
  display: flex;
  flex-direction: column;
  background:
    linear-gradient(165deg, #121826 0%, #070b14 42%, #05070d 100%);
  box-shadow: 0 -8px 32px rgba(0, 0, 0, 0.35);
}

.detail-tab-bar {
  flex: 0 0 auto;
  display: flex;
  align-items: center;
  gap: 6px;
  padding: 8px 20px 0;
  border-bottom: 1px solid rgba(255, 255, 255, 0.08);
  background: rgba(7, 10, 16, 0.96);
}

.detail-tab {
  appearance: none;
  border: 0;
  margin: 0;
  padding: 10px 16px 12px;
  font: inherit;
  font-size: 14px;
  color: rgba(255, 255, 255, 0.55);
  background: transparent;
  border-radius: 10px 10px 0 0;
  cursor: pointer;
}

.detail-tab.active {
  color: #fff;
  background: rgba(255, 255, 255, 0.06);
  box-shadow: inset 0 -2px 0 #5b9cff;
  cursor: default;
}

.detail-tab-close {
  appearance: none;
  border: 0;
  margin-left: auto;
  width: 36px;
  height: 36px;
  border-radius: 10px;
  font: inherit;
  font-size: 22px;
  line-height: 1;
  color: rgba(255, 255, 255, 0.65);
  background: transparent;
  cursor: pointer;
}

.detail-tab-close:hover,
.detail-tab:hover:not(.active) {
  color: #fff;
  background: rgba(255, 255, 255, 0.08);
}

.detail-tab-scroll {
  flex: 1 1 auto;
  min-height: 0;
  overflow: auto;
  -webkit-overflow-scrolling: touch;
}
</style>
