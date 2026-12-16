import express from "express";
import fs from "node:fs";
import http from "node:http";
import https from "node:https";
import { pushNote } from "./local-inbox.js";

import { getApiOrigin, getDeviceHeaders } from "./runtime-config.js";

const GATEWAY_SECRET = process.env.GATEWAY_SECRET ?? "gamefun-local-gateway";

function emptyState() {
  return { activeLicenseId: null, users: {} };
}

function readState(dataFile) {
  if (!fs.existsSync(dataFile)) return emptyState();
  const data = JSON.parse(fs.readFileSync(dataFile, "utf8"));
  if (!data || typeof data !== "object") return emptyState();
  if (!data.users || typeof data.users !== "object") data.users = {};
  return data;
}

function writeState(dataFile, state) {
  fs.mkdirSync(pathDir(dataFile), { recursive: true });
  const tmp = `${dataFile}.tmp`;
  fs.writeFileSync(tmp, JSON.stringify(state, null, 2));
  fs.renameSync(tmp, dataFile);
}

function pathDir(file) {
  return file.slice(0, Math.max(file.lastIndexOf("/"), file.lastIndexOf("\\"), 0)) || ".";
}

function activeUser(state) {
  if (!state.activeLicenseId) return null;
  return state.users[String(state.activeLicenseId)] || null;
}

function publicLicense(user) {
  if (!user) return null;
  return {
    id: user.licenseId,
    name: user.name || "",
    token_hint: user.tokenHint || "",
    status: user.status || "",
    status_label: user.statusLabel || "",
    expires_at: user.expiresAt || null,
  };
}

function rememberLicense(user, license) {
  if (!license) return;
  if (license.name != null) user.name = license.name;
  if (license.token_hint) user.tokenHint = license.token_hint;
  if (license.status) user.status = license.status;
  if (license.status_label) user.statusLabel = license.status_label;
  if (license.expires_at) user.expiresAt = license.expires_at;
}

function ensureWishFields(user) {
  if (!Array.isArray(user.wishItems)) user.wishItems = [];
  if (!Array.isArray(user.pendingWishRemoves)) user.pendingWishRemoves = [];
  return user;
}

function clip(value, max) {
  return String(value || "").trim().slice(0, max);
}

function normalize(game, synced) {
  const id = Number(game?.id);
  return {
    id,
    title: clip(game?.title, 200),
    cover_url: clip(game?.cover_url, 500),
    platform: clip(game?.platform, 32),
    platform_label: clip(game?.platform_label, 64),
    wishlisted_at: game?.wishlisted_at || new Date().toISOString(),
    wishlist_status: game?.wishlist_status || "pending",
    synced: Boolean(synced),
  };
}

function upsertItem(user, item) {
  ensureWishFields(user);
  const rest = user.wishItems.filter((row) => row.id !== item.id);
  user.wishItems = [item, ...rest].slice(0, 2000);
}

function pendingCount(user) {
  ensureWishFields(user);
  const unsynced = user.wishItems.filter((item) => !item.synced).length;
  return unsynced + user.pendingWishRemoves.length;
}

function cloud(method, pathname, { token, body, userAgent } = {}) {
  return new Promise((resolve) => {
    let settled = false;
    const finish = (value) => {
      if (settled) return;
      settled = true;
      resolve(value);
    };
    let target;
    try {
      target = new URL(pathname, getApiOrigin());
    } catch {
      finish({ ok: false, status: 0, data: { error: "api_unavailable" } });
      return;
    }
    const payload = body == null ? null : JSON.stringify(body);
    const headers = {
      accept: "application/json",
      "x-gamefun-gateway": GATEWAY_SECRET,
      "user-agent": userAgent || "GameFun-PS5Client/1.0",
    };
    if (token) {
      headers["x-gamefun-license"] = token;
      Object.assign(headers, getDeviceHeaders());
    }
    if (payload) {
      headers["content-type"] = "application/json";
      headers["content-length"] = Buffer.byteLength(payload);
    }
    const transport = target.protocol === "https:" ? https : http;
    const req = transport.request(
      {
        protocol: target.protocol,
        hostname: target.hostname,
        port: target.port,
        path: `${target.pathname}${target.search}`,
        method,
        headers,
      },
      (res) => {
        const chunks = [];
        res.on("data", (chunk) => chunks.push(chunk));
        res.on("end", () => {
          const text = Buffer.concat(chunks).toString("utf8");
          let data = {};
          try {
            data = text ? JSON.parse(text) : {};
          } catch {
            data = { error: "api_unavailable" };
          }
          const status = res.statusCode || 0;
          finish({ ok: status >= 200 && status < 300, status, data });
        });
      },
    );
    req.setTimeout(8000, () => {
      req.destroy();
      finish({ ok: false, status: 0, data: { error: "api_unavailable" } });
    });
    req.on("error", () => {
      finish({ ok: false, status: 0, data: { error: "api_unavailable" } });
    });
    if (payload) req.write(payload);
    req.end();
  });
}

async function flushWish(user, req) {
  ensureWishFields(user);
  if (!user?.token) return "license_missing";
  const userAgent = req.headers["user-agent"];
  let warning = null;

  const removes = [...user.pendingWishRemoves];
  const still = [];
  for (let index = 0; index < removes.length; index += 1) {
    const gameId = removes[index];
    const result = await cloud("DELETE", `/api/wishlists/${gameId}`, {
      token: user.token,
      userAgent,
    });
    if (result.ok || result.status === 404) continue;
    still.push(...removes.slice(index));
    user.pendingWishRemoves = still;
    if (result.status === 403) return result.data?.error || "license_invalid";
    warning = result.data?.error || "api_unavailable";
    break;
  }
  if (!still.length) user.pendingWishRemoves = [];

  const items = [...user.wishItems];
  const next = [];
  for (let index = 0; index < items.length; index += 1) {
    const item = items[index];
    if (item.synced) {
      next.push(item);
      continue;
    }
    const result = await cloud("POST", "/api/wishlists", {
      token: user.token,
      userAgent,
      body: { game_id: item.id },
    });
    if (result.ok && result.data?.game) {
      rememberLicense(user, result.data.license);
      next.push(normalize(result.data.game, true));
      continue;
    }
    if (result.status === 404) continue;
    next.push(item, ...items.slice(index + 1));
    user.wishItems = next;
    if (result.status === 403) return result.data?.error || "license_invalid";
    warning = warning || result.data?.error || "api_unavailable";
    break;
  }
  user.wishItems = next;

  const listed = await cloud("GET", "/api/wishlists", { token: user.token, userAgent });
  if (!listed.ok) return warning || listed.data?.error || "api_unavailable";
  rememberLicense(user, listed.data.license);
  const removed = new Set(user.pendingWishRemoves || []);
  const localById = new Map((user.wishItems || []).map((item) => [item.id, item]));
  const cloudGames = [];
  const cloudIds = new Set();
  for (const game of listed.data.games || []) {
    const id = Number(game.id);
    if (!id || removed.has(id)) continue;
    cloudIds.add(id);
    const next = normalize(game, true);
    // 云端条目偶发缺封面时，保留本机加入时带上的 cover_url，避免心愿单先空白后需硬刷新才出图
    const prev = localById.get(id);
    if (!next.cover_url && prev?.cover_url) next.cover_url = prev.cover_url;
    cloudGames.push(next);
  }
  const extras = user.wishItems.filter(
    (item) => !item.synced && !cloudIds.has(item.id) && !removed.has(item.id),
  );
  user.wishItems = [...extras, ...cloudGames].slice(0, 2000);
  return warning;
}

function createWishlistRouter(favoritesFile, notesFile) {
  const router = express.Router();
  router.use(express.json({ limit: "64kb" }));

  let chain = Promise.resolve();
  const withLock = (fn) => {
    const run = chain.then(fn, fn);
    chain = run.then(
      () => undefined,
      () => undefined,
    );
    return run;
  };

  const fail = (res, error) => {
    console.error("local wishlists failed", error);
    if (!res.headersSent) res.status(500).json({ error: "wishlist_store_failed" });
  };

  router.get("/wishlists", (req, res) => {
    withLock(async () => {
      const state = readState(favoritesFile);
      const user = activeUser(state);
      if (!user) {
        return { status: 200, body: { bound: false, license: null, games: [], pending: 0 } };
      }
      ensureWishFields(user);
      const warning = await flushWish(user, req);
      writeState(favoritesFile, state);
      return {
        status: 200,
        body: {
          bound: true,
          license: publicLicense(user),
          games: user.wishItems || [],
          pending: pendingCount(user),
          warning,
        },
      };
    })
      .then((result) => {
        res.status(result.status).json(result.body);
      })
      .catch((error) => fail(res, error));
  });

  router.get("/wishlists/:gameId", (req, res) => {
    withLock(async () => {
      const gameId = Number(req.params.gameId);
      if (!Number.isInteger(gameId) || gameId <= 0) {
        return { status: 400, body: { error: "game_id_required" } };
      }
      const state = readState(favoritesFile);
      const user = activeUser(state);
      if (!user) {
        return { status: 200, body: { bound: false, wishlisted: false, license: null } };
      }
      ensureWishFields(user);
      const warning = await flushWish(user, req);
      writeState(favoritesFile, state);
      const wishlisted = user.wishItems.some((item) => item.id === gameId);
      return {
        status: 200,
        body: { bound: true, wishlisted, license: publicLicense(user), warning },
      };
    })
      .then((result) => {
        res.status(result.status).json(result.body);
      })
      .catch((error) => fail(res, error));
  });

  router.post("/wishlists", (req, res) => {
    withLock(() => addWishlist(favoritesFile, notesFile, req))
      .then((result) => {
        res.status(result.status).json(result.body);
      })
      .catch((error) => fail(res, error));
  });

  router.delete("/wishlists/:gameId", (req, res) => {
    withLock(() => removeWishlist(favoritesFile, req))
      .then((result) => {
        res.status(result.status).json(result.body);
      })
      .catch((error) => fail(res, error));
  });

  return router;
}

async function addWishlist(favoritesFile, notesFile, req) {
  const state = readState(favoritesFile);
  const user = activeUser(state);
  if (!user?.token) return { status: 403, body: { error: "license_missing" } };
  ensureWishFields(user);
  const gameId = Number(req.body?.game_id);
  if (!Number.isInteger(gameId) || gameId <= 0) {
    return { status: 400, body: { error: "game_id_required" } };
  }
  const previousRemoves = [...user.pendingWishRemoves];
  user.pendingWishRemoves = previousRemoves.filter((id) => id !== gameId);
  const result = await cloud("POST", "/api/wishlists", {
    token: user.token,
    userAgent: req.headers["user-agent"],
    body: { game_id: gameId },
  });
  if (result.ok && result.data?.game) {
    rememberLicense(user, result.data.license);
    upsertItem(user, normalize(result.data.game, true));
    writeState(favoritesFile, state);
    if (notesFile) {
      try {
        pushNote(notesFile, {
          type: "wishlist",
          title: "已加入心愿单",
          body: `「${result.data.game.title || `游戏 #${gameId}`}」已通知管理员补 NAS 安装包`,
          href: "/wishlists",
        });
      } catch {
        /* ignore note failure */
      }
    }
    return {
      status: 200,
      body: {
        wishlisted: true,
        synced: true,
        notified_admin: true,
        game: user.wishItems.find((item) => item.id === gameId),
        license: publicLicense(user),
      },
    };
  }
  if (result.status === 400 || result.status === 403 || result.status === 404) {
    user.pendingWishRemoves = previousRemoves;
    writeState(favoritesFile, state);
    return {
      status: result.status,
      body: { error: result.data?.error || "wishlist_failed" },
    };
  }
  upsertItem(
    user,
    normalize(
      {
        id: gameId,
        title: req.body?.title,
        cover_url: req.body?.cover_url,
        platform: req.body?.platform,
        platform_label: req.body?.platform_label,
      },
      false,
    ),
  );
  writeState(favoritesFile, state);
  return {
    status: 200,
    body: {
      wishlisted: true,
      synced: false,
      notified_admin: false,
      game: user.wishItems.find((item) => item.id === gameId),
      license: publicLicense(user),
    },
  };
}

async function removeWishlist(favoritesFile, req) {
  const gameId = Number(req.params.gameId);
  if (!Number.isInteger(gameId) || gameId <= 0) {
    return { status: 400, body: { error: "game_id_required" } };
  }
  const state = readState(favoritesFile);
  const user = activeUser(state);
  if (!user?.token) return { status: 403, body: { error: "license_missing" } };
  ensureWishFields(user);
  const items = [...user.wishItems];
  const previous = items.find((item) => item.id === gameId) || null;
  user.wishItems = items.filter((item) => item.id !== gameId);
  if (previous?.synced) {
    user.pendingWishRemoves = Array.from(new Set([...user.pendingWishRemoves, gameId]));
  }
  const result = await cloud("DELETE", `/api/wishlists/${gameId}`, {
    token: user.token,
    userAgent: req.headers["user-agent"],
  });
  if (result.ok || result.status === 404) {
    user.pendingWishRemoves = user.pendingWishRemoves.filter((id) => id !== gameId);
    rememberLicense(user, result.data?.license);
    writeState(favoritesFile, state);
    return { status: 200, body: { wishlisted: false, synced: true, license: publicLicense(user) } };
  }
  if (result.status === 403) {
    user.wishItems = items;
    user.pendingWishRemoves = user.pendingWishRemoves.filter((id) => id !== gameId);
    writeState(favoritesFile, state);
    return { status: 403, body: { error: result.data?.error || "license_invalid" } };
  }
  writeState(favoritesFile, state);
  return { status: 200, body: { wishlisted: false, synced: false, license: publicLicense(user) } };
}

export { createWishlistRouter };
