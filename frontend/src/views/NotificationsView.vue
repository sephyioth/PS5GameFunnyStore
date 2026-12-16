<script setup>
import { onMounted, ref } from "vue";
import { request } from "../api/http.js";

const loading = ref(true);
const error = ref("");
const notifications = ref([]);
const unread = ref(0);

function formatTime(value) {
  if (!value) return "";
  return String(value).replace("T", " ").replace(/\.\d+Z$/, "").replace("Z", "");
}

async function load() {
  loading.value = true;
  error.value = "";
  try {
    const data = await request("/api/client/notifications");
    notifications.value = data.notifications || [];
    unread.value = Number(data.unread) || 0;
  } catch {
    error.value = "消息暂时读不到";
    notifications.value = [];
  } finally {
    loading.value = false;
  }
}

async function markAll() {
  try {
    const data = await request("/api/client/notifications/read-all", { method: "POST" });
    notifications.value = data.notifications || [];
    unread.value = 0;
  } catch {
    error.value = "标记已读失败";
  }
}

async function markOne(item) {
  if (item.read) return;
  try {
    const data = await request(`/api/client/notifications/${item.id}/read`, { method: "POST" });
    notifications.value = data.notifications || [];
    unread.value = Number(data.unread) || 0;
  } catch {
    /* keep */
  }
}

onMounted(load);
</script>

<template>
  <section class="page inbox-page">
    <div class="inbox-head">
      <div>
        <h1 class="store-heading">消息通知</h1>
        <p class="inbox-sub">空间告警、下载进度都会出现在这里</p>
      </div>
      <button type="button" class="fav-text" :disabled="!unread" @click="markAll">
        全部已读
      </button>
    </div>

    <p v-if="loading" class="store-msg">正在读取消息…</p>
    <p v-else-if="error" class="store-msg">{{ error }}</p>
    <p v-else-if="!notifications.length" class="store-msg">暂时没有新消息</p>

    <ul v-else class="note-list">
      <li v-for="item in notifications" :key="item.id" :class="{ unread: !item.read }">
        <button type="button" class="note-card" @click="markOne(item)">
          <div class="note-card-top">
            <strong>{{ item.title }}</strong>
            <span>{{ formatTime(item.created_at) }}</span>
          </div>
          <p>{{ item.body }}</p>
          <router-link
            v-if="item.href"
            class="note-link"
            :to="item.href"
            @click.stop
          >
            去处理
          </router-link>
        </button>
      </li>
    </ul>
  </section>
</template>
