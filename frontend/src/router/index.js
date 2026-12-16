import { createRouter, createWebHistory } from "vue-router";
import HomeView from "../views/HomeView.vue";
import FavoritesView from "../views/FavoritesView.vue";
import WishlistView from "../views/WishlistView.vue";
import GameDetailView from "../views/GameDetailView.vue";
import NotificationsView from "../views/NotificationsView.vue";
import DownloadsView from "../views/DownloadsView.vue";
import OfflineSettingsView from "../views/OfflineSettingsView.vue";

export const router = createRouter({
  history: createWebHistory(),
  routes: [
    { path: "/", name: "home", component: HomeView, meta: { list: true } },
    { path: "/favorites", name: "favorites", component: FavoritesView, meta: { list: true } },
    { path: "/wishlists", name: "wishlists", component: WishlistView, meta: { list: true } },
    { path: "/notifications", name: "notifications", component: NotificationsView },
    { path: "/downloads", name: "downloads", component: DownloadsView },
    {
      path: "/games/:id",
      name: "game-detail",
      component: GameDetailView,
      meta: { overlay: true },
    },
    { path: "/offline", name: "offline", component: OfflineSettingsView },
  ],
  scrollBehavior(to, from, savedPosition) {
    /* 详情是叠层 Tab，不驱动窗口滚动 */
    if (to.meta?.overlay || from.meta?.overlay) return false;
    if (savedPosition) return savedPosition;
    return { top: 0 };
  },
});
