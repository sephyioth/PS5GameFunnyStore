<script setup>
/**
 * 封面：先显示应用目录缓存（/cache/covers/<按地址命名>），再拉网上图替换并回写磁盘。
 * PS5 WebView 的 Cache API 不能跨启动保留，所以落盘走边车，不走 caches.open。
 */
import { onBeforeUnmount, onMounted, ref, watch } from "vue";
import { coverCacheSrc } from "../utils/coverCache.js";

const props = defineProps({
  src: { type: String, default: "" },
  alt: { type: String, default: "" },
  preloadMargin: { type: Number, default: 200 },
  retries: { type: Number, default: 1 },
});

const el = ref(null);
const displayUrl = ref("");
const state = ref(props.src ? "loading" : "empty");
const fromDisk = ref(false);

const inflight = typeof Map !== "undefined" ? new Map() : null;
let io = null;
let currentSrc = "";
let diskSrc = "";
let networkDone = false;

function nearViewport(target) {
  if (!target) return true;
  const rect = target.getBoundingClientRect();
  const margin = props.preloadMargin;
  return (
    rect.bottom > -margin &&
    rect.top < window.innerHeight + margin &&
    rect.right > -margin &&
    rect.left < window.innerWidth + margin
  );
}

function persistCover(url) {
  if (!url) return;
  fetch("/api/client/cache/cover", {
    method: "PUT",
    headers: { "Content-Type": "application/json" },
    body: JSON.stringify({ url }),
    cache: "no-store",
  }).catch(() => {});
}

async function fetchOriginal(url) {
  if (inflight?.has(url)) return inflight.get(url);
  const task = (async () => {
    let lastErr = null;
    for (let attempt = 0; attempt <= props.retries; attempt += 1) {
      try {
        const resp = await fetch(url, { credentials: "omit", cache: "force-cache" });
        if (!resp.ok) throw new Error(`image_http_${resp.status}`);
        await resp.blob();
        return url;
      } catch (err) {
        lastErr = err;
        if (attempt < props.retries) await new Promise((r) => setTimeout(r, 600));
      }
    }
    throw lastErr || new Error("image_failed");
  })();
  inflight?.set(url, task);
  try {
    return await task;
  } finally {
    inflight?.delete(url);
  }
}

async function loadNetwork() {
  const url = currentSrc;
  if (!url || networkDone) return;
  try {
    await fetchOriginal(url);
    if (currentSrc !== url) return;
    networkDone = true;
    if (fromDisk.value && displayUrl.value === diskSrc) return;
    displayUrl.value = url;
    fromDisk.value = false;
    state.value = "loaded";
    persistCover(url);
  } catch {
    if (currentSrc !== url) return;
    if (!fromDisk.value) state.value = "error";
  }
}

function showDiskFirst(url) {
  currentSrc = url;
  networkDone = false;
  diskSrc = coverCacheSrc(url);
  if (diskSrc) {
    displayUrl.value = diskSrc;
    fromDisk.value = true;
    state.value = "loaded";
  } else {
    displayUrl.value = "";
    fromDisk.value = false;
    state.value = url ? "loading" : "empty";
  }
}

function onImgError() {
  if (fromDisk.value && displayUrl.value === diskSrc) {
    fromDisk.value = false;
    displayUrl.value = "";
    state.value = currentSrc ? "loading" : "empty";
    if (nearViewport(el.value) || typeof IntersectionObserver === "undefined") {
      loadNetwork();
    }
    return;
  }
  if (!fromDisk.value && !networkDone) state.value = "error";
}

function onImgLoad() {
  if (state.value !== "error") state.value = "loaded";
  if (fromDisk.value) networkDone = true;
}

onMounted(() => {
  if (props.src) showDiskFirst(props.src);
  if (typeof IntersectionObserver === "undefined") {
    if (!diskSrc) loadNetwork();
    return;
  }
  io = new IntersectionObserver(
    (entries) => {
      if (entries.some((e) => e.isIntersecting) && nearViewport(el.value)) {
        if (!fromDisk.value || !displayUrl.value) loadNetwork();
      }
    },
    { rootMargin: `${props.preloadMargin}px 0px` },
  );
  if (el.value) io.observe(el.value);
});

onBeforeUnmount(() => {
  io?.disconnect();
  io = null;
});

watch(
  () => props.src,
  (url) => {
    if (!url) {
      currentSrc = "";
      displayUrl.value = "";
      state.value = "empty";
      return;
    }
    showDiskFirst(url);
    if (!diskSrc && (nearViewport(el.value) || typeof IntersectionObserver === "undefined")) {
      loadNetwork();
    }
  },
);
</script>

<template>
  <div
    ref="el"
    class="smart-img"
    :class="{
      'is-loaded': state === 'loaded' && displayUrl,
      'is-disk': fromDisk,
      'is-error': state === 'error',
    }"
  >
    <div v-if="state === 'loading' && !displayUrl" class="smart-img-skeleton" aria-hidden="true">
      <span class="smart-img-shimmer" />
    </div>
    <img
      v-if="displayUrl && state !== 'error'"
      class="smart-img-el"
      :src="displayUrl"
      :alt="alt"
      decoding="async"
      draggable="false"
      @load="onImgLoad"
      @error="onImgError"
    />
    <div v-if="state === 'error'" class="smart-img-error" aria-hidden="true">
      <svg viewBox="0 0 24 24">
        <path
          d="M4 5h16a1 1 0 0 1 1 1v12a1 1 0 0 1-1 1H4a1 1 0 0 1-1-1V6a1 1 0 0 1 1-1Zm0 3 8 6 8-6"
          fill="none"
          stroke="currentColor"
          stroke-width="1.5"
          stroke-linejoin="round"
        />
      </svg>
    </div>
  </div>
</template>

<style scoped>
.smart-img {
  position: relative;
  width: 100%;
  height: 100%;
  overflow: hidden;
  background: #141a28;
}

.smart-img-el {
  display: block;
  width: 100%;
  height: 100%;
  object-fit: cover;
  opacity: 0;
  transform: scale(1.02);
  transition: opacity 0.28s ease, transform 0.42s var(--ease, ease);
}

.smart-img.is-loaded .smart-img-el,
.smart-img.is-disk .smart-img-el {
  opacity: 1;
  transform: none;
}

.smart-img.is-disk .smart-img-el {
  transition: none;
}

.smart-img-skeleton {
  position: absolute;
  inset: 0;
}

.smart-img-shimmer {
  position: absolute;
  inset: 0;
  background:
    linear-gradient(105deg,
      transparent 38%,
      rgba(255, 255, 255, 0.06) 46%,
      rgba(255, 255, 255, 0.1) 50%,
      rgba(255, 255, 255, 0.06) 54%,
      transparent 62%),
    linear-gradient(180deg, #1a2233 0%, #141a28 100%);
  background-size: 220% 100%, 100% 100%;
  animation: smart-img-sweep 1.4s linear infinite;
}

@keyframes smart-img-sweep {
  from { background-position: 130% 0, 0 0; }
  to   { background-position: -30% 0, 0 0; }
}

.smart-img-error {
  position: absolute;
  inset: 0;
  display: grid;
  place-items: center;
  color: rgba(255, 255, 255, 0.22);
}

.smart-img-error svg {
  width: 34%;
  height: 34%;
}
</style>
