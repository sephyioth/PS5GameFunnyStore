import express from "express";
import fs from "node:fs";
import path from "node:path";
import { fileURLToPath } from "node:url";
import { createClientRouter } from "./local-favorites.js";
import { createInboxRouter } from "./local-inbox.js";
import { createInstalledRouter } from "./local-installed.js";
import { createPlayActivityRouter } from "./local-play-activity.js";
import { createStorageRouter } from "./local-storage.js";
import { createWishlistRouter } from "./local-wishlists.js";
import { ALLOWED_PATHS, createApiProxy } from "./proxy.js";
import { createCoverCache } from "./local-cover-cache.js";

const currentDir = path.dirname(fileURLToPath(import.meta.url));
// 默认对局域网开放；开发时由 start-ps5-client.sh 把网关改到 :3200，避免与 Vite :31020 冲突
const host =
  process.env.PS5_CLIENT_HOST || process.env.HOST || "0.0.0.0";
const port = Number(process.env.PS5_CLIENT_PORT || process.env.PORT || 31020);
const dist = path.resolve(currentDir, "../../frontend/dist");
const dataDir = path.resolve(currentDir, "../data");

const app = express();
app.disable("x-powered-by");
const favoritesFile = path.join(dataDir, "favorites.json");
const storagePrefFile = path.join(dataDir, "storage-pref.json");
const queueFile = path.join(dataDir, "download-queue.json");
const notesFile = path.join(dataDir, "notifications.json");

const inbox = createInboxRouter({
  queueFile,
  notesFile,
  storagePrefFile,
  favoritesFile,
});

const coverCache = createCoverCache({ dataDir });
app.use("/api/client", coverCache.api);
app.use("/cache", coverCache.files);
app.use("/api/client", createClientRouter(favoritesFile));
app.use("/api/client", createWishlistRouter(favoritesFile, notesFile));
app.use("/api/client", createPlayActivityRouter(favoritesFile));
app.use("/api/client", createInstalledRouter({ favoritesFile }));
app.use(
  "/api/client",
  createStorageRouter({
    prefFile: storagePrefFile,
    queueFile,
    notesFile,
    favoritesFile,
    enqueueDownload: inbox.enqueueDownload,
    startDownload: () => inbox.worker.pumpQueue(),
  }),
);
app.use("/api/client", inbox.router);
app.use(createApiProxy(ALLOWED_PATHS));

if (fs.existsSync(dist)) {
  app.use(express.static(dist));
  app.get("*", (_req, res) => {
    res.sendFile(path.join(dist, "index.html"));
  });
} else {
  app.use((_req, res) => {
    res.status(404).type("text/plain").send("frontend_not_built");
  });
}

app.listen(port, host, () => {
  console.log(`ps5-client server listening on http://${host}:${port}`);
});
