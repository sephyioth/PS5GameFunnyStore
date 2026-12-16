import { defineConfig, loadEnv } from "vite";
import vue from "@vitejs/plugin-vue";

export default defineConfig(({ mode }) => {
  const env = loadEnv(mode, process.cwd(), "");
  // 默认 ::（双栈）：macOS 浏览器常把 localhost 解析成 ::1，只听 0.0.0.0 会打不开
  const hostRaw = env.VITE_HOST || process.env.VITE_HOST || "::";
  const host = hostRaw === "true" ? true : hostRaw === "false" ? false : hostRaw;
  const port = Number(env.VITE_PORT || process.env.VITE_PORT || 31020);
  const gateway =
    env.VITE_API_PROXY || process.env.VITE_API_PROXY || "http://127.0.0.1:3200";
  const hmrHost = env.VITE_HMR_HOST || process.env.VITE_HMR_HOST || "";

  /** @type {import('vite').UserConfig['server']} */
  const server = {
    host,
    port,
    strictPort: true,
    proxy: {
      "/api": gateway,
      "/images": gateway,
      "/cache": gateway,
    },
  };

  // PS5-SDK / 局域网访问时，HMR 必须指向电脑局域网 IP，否则热更新连不上
  if (hmrHost) {
    server.hmr = {
      host: hmrHost,
      clientPort: port,
      protocol: "ws",
    };
  }

  return {
    plugins: [vue()],
    server,
  };
});
