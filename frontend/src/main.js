import { createApp } from "vue";
import App from "./App.vue";
import { router } from "./router/index.js";
import { isPs5Runtime } from "./runtime.js";
import "./styles.css";

/** 仅 PS5：铺满视口 + 请求全屏；PC 浏览器保持窗口模式 */
function applyRuntimeChrome() {
  if (!isPs5Runtime()) return;

  const root = document.documentElement;
  root.classList.add("runtime-ps5");
  document.body.classList.add("runtime-ps5");

  const tryFs = () => {
    const el = document.documentElement;
    const req =
      el.requestFullscreen ||
      el.webkitRequestFullscreen ||
      el.webkitRequestFullScreen;
    if (!req) return;
    try {
      const ret = req.call(el);
      if (ret && typeof ret.catch === "function") ret.catch(() => {});
    } catch {
      /* ignore */
    }
  };
  window.addEventListener("pointerdown", tryFs, { once: true, passive: true });
  window.addEventListener("keydown", tryFs, { once: true });
}

applyRuntimeChrome();
createApp(App).use(router).mount("#app");
