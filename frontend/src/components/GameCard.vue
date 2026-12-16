<script setup>
const props = defineProps({
  game: {
    type: Object,
    required: true,
  },
  focused: {
    type: Boolean,
    default: false,
  },
});

import { computed } from "vue";
import { useRouter } from "vue-router";
import SmartImage from "./SmartImage.vue";

const router = useRouter();

/** NAS 实际占用（size_mb）→ 十进制 GB/MB 角标（与群晖/网盘口径一致）；无数据不显示 */
const sizeLabel = computed(() => {
  const g = props.game || {};
  const mb = Number(g.size_mb) || 0;
  if (mb <= 0) return "";
  const bytes = mb * 1024 * 1024;
  if (bytes < 1e9) return `${Math.max(1, Math.round(bytes / 1e6))} MB`;
  const gb = bytes / 1e9;
  return `${gb >= 100 ? Math.round(gb) : gb.toFixed(1)} GB`;
});

/** 评分 / 热度 → 金银铜档位（0 不展示） */
const ratingMedal = computed(() => {
  const score = Number(props.game?.rating_score) || 0;
  if (score <= 0) return null;
  const tier = score >= 9 ? "gold" : score >= 7.5 ? "silver" : score >= 6 ? "bronze" : "plain";
  const text = Number.isInteger(score) ? String(score) : score.toFixed(1);
  return { tier, text, title: `评分 ${text}` };
});

const popularityMedal = computed(() => {
  const score = Number(props.game?.popularity_score) || 0;
  if (score <= 0) return null;
  const tier = score >= 90 ? "gold" : score >= 75 ? "silver" : score >= 60 ? "bronze" : "plain";
  return { tier, text: String(Math.round(score)), title: `热度 ${Math.round(score)}` };
});

/**
 * 打开详情：同页推入 /games/:id，由 App 以 Tab 叠层展示；底层列表不卸载。
 * Ctrl/Cmd/中键仍走浏览器新标签（默认 <a> 行为）。
 */
function openDetail(event) {
  const href = `/games/${props.game.id}`;
  if (event.metaKey || event.ctrlKey || event.button === 1) return;
  event.preventDefault();
  router.push({ path: href, state: { back: true } });
}
</script>

<template>
  <a
    class="game-tile"
    :class="{ focused }"
    :href="`/games/${game.id}`"
    :data-game-id="game.id"
    tabindex="-1"
    @click="openDetail"
  >
    <div class="tile-art">
      <SmartImage v-if="game.cover_url" :src="game.cover_url" :alt="game.title" />
      <div v-else class="tile-fallback">{{ game.title }}</div>
      <div class="tile-shade" aria-hidden="true" />
      <span
        v-if="game.platform_label || game.platform"
        class="tile-platform"
      >
        {{ game.platform_label || String(game.platform || "").toUpperCase() }}
      </span>
      <div class="tile-badges-tr">
        <!-- 本机状态三态：已安装 > 下载中/暂停 > 可下载 -->
        <span
          v-if="game.local_installed"
          class="tile-ready is-installed"
          title="本机已安装，可直接游玩"
          aria-label="已安装"
        >
          <!-- 手柄图标：白底反转配色，与蓝色系统一 -->
          <svg class="tile-ready-icon" viewBox="0 0 24 24" aria-hidden="true">
            <path
              d="M7.2 6.5h9.6c2.9 0 5.1 2.5 4.8 5.4l-.4 3.6c-.2 1.8-1.7 3.1-3.5 3.1-1.1 0-2.2-.6-2.8-1.5l-.8-1.3H9.9l-.8 1.3c-.6.9-1.7 1.5-2.8 1.5-1.8 0-3.3-1.3-3.5-3.1l-.4-3.6c-.3-2.9 1.9-5.4 4.8-5.4Z"
              fill="none"
              stroke="currentColor"
              stroke-width="1.9"
              stroke-linejoin="round"
            />
            <path
              d="M7.3 10v4M5.3 12h4"
              fill="none"
              stroke="currentColor"
              stroke-width="1.9"
              stroke-linecap="round"
            />
            <circle cx="15.2" cy="11" r="1.15" fill="currentColor" />
            <circle cx="17.6" cy="13" r="1.15" fill="currentColor" />
          </svg>
        </span>
        <span
          v-else-if="game.local_paused"
          class="tile-ready is-paused"
          :title="`下载已暂停 ${game.local_download_pct || 0}%`"
          aria-label="已暂停"
        >
          <svg class="tile-ready-icon" viewBox="0 0 24 24" aria-hidden="true">
            <path
              d="M9 6.5v11M15 6.5v11"
              fill="none"
              stroke="currentColor"
              stroke-width="2.6"
              stroke-linecap="round"
            />
          </svg>
        </span>
        <span
          v-else-if="game.local_downloading"
          class="tile-ready is-downloading"
          :title="game.local_queued ? '排队等待下载' : `下载中 ${game.local_download_pct || 0}%`"
          aria-label="下载中"
        >
          <!-- 3/4 圆环 + 旋转动画：下载进行中 -->
          <svg class="tile-ready-icon" viewBox="0 0 24 24" aria-hidden="true">
            <path
              d="M12 4.5a7.5 7.5 0 1 1-7.5 7.5"
              fill="none"
              stroke="currentColor"
              stroke-width="2.6"
              stroke-linecap="round"
            />
          </svg>
        </span>
        <span
          v-else-if="game.has_nas_file"
          class="tile-ready"
          title="本地已有安装包，可直接下载安装"
          aria-label="可下载"
        >
          <!-- 下载箭头图标：蓝色圆底 + 白色箭头入托盘，电视远距离可辨 -->
          <svg class="tile-ready-icon" viewBox="0 0 24 24" aria-hidden="true">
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
        </span>
        <span v-if="sizeLabel" class="tile-size">{{ sizeLabel }}</span>
      </div>
      <div
        v-if="ratingMedal || popularityMedal"
        class="tile-medals"
        aria-label="评分与热度"
      >
        <span
          v-if="ratingMedal"
          class="tile-medal"
          :class="ratingMedal.tier"
          :title="ratingMedal.title"
        >
          <i class="tile-medal-icon" aria-hidden="true" />
          <em>评</em>{{ ratingMedal.text }}
        </span>
        <span
          v-if="popularityMedal"
          class="tile-medal"
          :class="popularityMedal.tier"
          :title="popularityMedal.title"
        >
          <i class="tile-medal-icon" aria-hidden="true" />
          <em>热</em>{{ popularityMedal.text }}
        </span>
      </div>
      <div class="tile-meta">
        <span class="tile-title">{{ game.title }}</span>
      </div>
    </div>
  </a>
</template>
