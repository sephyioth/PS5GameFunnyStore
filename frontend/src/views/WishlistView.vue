<script setup>
import { computed, nextTick, onActivated, onMounted, onUnmounted, ref } from "vue";
import { useRouter } from "vue-router";
import GameCard from "../components/GameCard.vue";
import { request } from "../api/http.js";
import { wishlistErrorText } from "../api/wishlists.js";
import { mergeLocalStates } from "../api/localStates.js";

defineOptions({ name: "WishlistView" });

const WISHLIST_CHANGED = "gamefun:wishlists-changed";

const router = useRouter();
const games = ref([]);
const bound = ref(false);
const license = ref(null);
const pending = ref(0);
const warning = ref("");
const error = ref("");
const loading = ref(true);
const ready = ref(false);
const focusIndex = ref(0);

function gridCols() {
  const w = window.innerWidth;
  if (w <= 640) return 2;
  if (w <= 900) return 3;
  if (w <= 1200) return 4;
  return 5;
}

const licenseLabel = computed(() => {
  if (!license.value) return "";
  return license.value.name || license.value.token_hint || "当前用户";
});

async function load() {
  loading.value = true;
  error.value = "";
  try {
    // 先确认本次登录会话，再拉心愿单（不二次填写 License）
    const session = await request("/api/client/session", { silent: true }).catch(() => null);
    if (session?.bound) {
      bound.value = true;
      license.value = session.license || null;
    }
    const data = await request("/api/client/wishlists");
    bound.value = !!data.bound || !!session?.bound;
    license.value = data.license || session?.license || null;
    games.value = data.games || [];
    pending.value = Number(data.pending) || 0;
    warning.value = data.warning ? wishlistErrorText(data.warning) : "";
    /* 列表就绪后补本机三态（已安装/下载中/暂停），失败不打断 */
    mergeLocalStates(games).catch(() => {});
    if (!bound.value) {
      error.value = "当前未登录，请先在启动页用 License 登录后再看心愿单";
    }
    focusIndex.value = 0;
  } catch (err) {
    error.value = wishlistErrorText(err);
    games.value = [];
  } finally {
    loading.value = false;
    ready.value = true;
  }
}

async function unbind() {
  try {
    await request("/api/client/session", { method: "DELETE" });
    bound.value = false;
    license.value = null;
    games.value = [];
    pending.value = 0;
    warning.value = "";
    error.value = "已退出登录，请重新打开客户端用 License 登录";
    window.dispatchEvent(new CustomEvent("gamefun:server-updated"));
  } catch (err) {
    error.value = wishlistErrorText(err);
  }
}

function scrollFocusIntoView() {
  const id = games.value[focusIndex.value]?.id;
  if (id == null) return;
  document
    .querySelector(`.game-tile[data-game-id="${id}"]`)
    ?.scrollIntoView({ block: "nearest", behavior: "smooth" });
}

function moveGrid(dx, dy) {
  if (!games.value.length) return;
  const cols = gridCols();
  const rows = Math.ceil(games.value.length / cols);
  let row = Math.floor(focusIndex.value / cols);
  let col = focusIndex.value % cols;
  col = Math.min(Math.max(col + dx, 0), cols - 1);
  row = Math.min(Math.max(row + dy, 0), rows - 1);
  let next = row * cols + col;
  if (next >= games.value.length) next = games.value.length - 1;
  focusIndex.value = next;
  scrollFocusIntoView();
}

function onKeydown(event) {
  const tag = (event.target?.tagName || "").toLowerCase();
  if (tag === "input" || tag === "textarea" || event.target?.isContentEditable) return;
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
    moveGrid(0, -1);
  } else if (key === "Enter" || key === " ") {
    event.preventDefault();
    const game = games.value[focusIndex.value];
    if (game) router.push(`/games/${game.id}`);
  }
}

onMounted(() => {
  window.addEventListener("keydown", onKeydown);
  window.addEventListener(WISHLIST_CHANGED, load);
});

/** keep-alive 下再次进入不会触发 onMounted，需在激活时重拉，否则封面/列表是旧缓存 */
onActivated(async () => {
  await load();
  await nextTick();
  scrollFocusIntoView();
});

onUnmounted(() => {
  window.removeEventListener("keydown", onKeydown);
  window.removeEventListener(WISHLIST_CHANGED, load);
});
</script>

<template>
  <section class="store fav-page">
    <div class="store-body">
      <div class="fav-head">
        <div>
          <h1 class="store-heading">我的心愿单</h1>
          <p v-if="!ready" class="fav-user">正在读取心愿单…</p>
          <p v-else-if="bound" class="fav-user">当前用户 {{ licenseLabel }}</p>
          <p v-else class="fav-user">使用本次登录的 License 账号</p>
        </div>
        <div v-if="bound" class="fav-head-actions">
          <button type="button" class="fav-text" @click="unbind">退出登录</button>
        </div>
      </div>

      <p v-if="error" class="store-msg">{{ error }}</p>
      <p v-else-if="warning" class="store-msg">{{ warning }}</p>
      <p v-if="pending" class="store-msg soft">有 {{ pending }} 条心愿单还在等待同步到云端</p>
      <p v-else-if="!loading && bound && !games.length && !error" class="store-msg">
        还没有心愿。打开没有安装包的游戏详情，点「加入到心愿单」。
      </p>

      <div v-if="games.length" class="tile-grid">
        <GameCard
          v-for="(game, index) in games"
          :key="game.id"
          :game="game"
          :focused="index === focusIndex"
          @mouseenter="focusIndex = index"
        />
      </div>
    </div>
  </section>
</template>
