import express from "express";
import fs from "node:fs";
import http from "node:http";
import https from "node:https";
import path from "node:path";
import {
  ensureDevice,
  getApiOrigin,
  getBootstrapPublic,
  getDeviceHeaders,
  getLicenseToken,
  setApiOrigin,
  setLicenseToken,
} from "./runtime-config.js";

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
  fs.mkdirSync(path.dirname(dataFile), { recursive: true });
  const tmp = `${dataFile}.tmp`;
  fs.writeFileSync(tmp, JSON.stringify(state, null, 2));
  fs.renameSync(tmp, dataFile);
}

function activeUser(state) {
  if (!state.activeLicenseId) return null;
  return state.users[String(state.activeLicenseId)] || null;
}

function avatarDir(dataFile) {
  return path.join(path.dirname(dataFile), "avatars");
}

function avatarFile(dataFile, licenseId) {
  return path.join(avatarDir(dataFile), `${Number(licenseId)}.jpg`);
}

function hasAvatar(dataFile, licenseId) {
  try {
    return fs.existsSync(avatarFile(dataFile, licenseId));
  } catch {
    return false;
  }
}

function publicLicense(user, dataFile) {
  if (!user) return null;
  const avatar =
    dataFile && user.licenseId && hasAvatar(dataFile, user.licenseId)
      ? `/api/client/profile/avatar?v=${user.avatarVersion || 1}`
      : "";
  return {
    id: user.licenseId,
    name: user.name || "",
    token_hint: user.tokenHint || "",
    status: user.status || "",
    status_label: user.statusLabel || "",
    expires_at: user.expiresAt || null,
    avatar_url: avatar,
  };
}

function publicProfile(user, dataFile) {
  if (!user) return null;
  return {
    ...publicLicense(user, dataFile),
    device_label: user.deviceLabel || "",
  };
}

function parseDataUrlImage(raw) {
  const text = String(raw || "").trim();
  if (!text) return { empty: true };
  const match = /^data:image\/(jpeg|jpg|png|webp);base64,([A-Za-z0-9+/=]+)$/i.exec(text);
  if (!match) return { error: "avatar_invalid" };
  const buf = Buffer.from(match[2], "base64");
  if (!buf.length || buf.length > 400 * 1024) return { error: "avatar_too_large" };
  return { buffer: buf };
}

function rememberLicense(user, license) {
  if (!license) return;
  if (license.name != null) user.name = license.name;
  if (license.token_hint) user.tokenHint = license.token_hint;
  if (license.status) user.status = license.status;
  if (license.status_label) user.statusLabel = license.status_label;
  if (license.expires_at) user.expiresAt = license.expires_at;
}

function cleanToken(raw) {
  let token = String(raw || "").trim();
  if (!token || token.length > 96) return "";
  // 8 位短码统一大写，便于手填
  if (/^[A-Za-z0-9]{8}$/.test(token)) token = token.toUpperCase();
  return token;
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
    favorited_at: game?.favorited_at || new Date().toISOString(),
    synced: Boolean(synced),
  };
}

function upsertItem(user, item) {
  const rest = (user.items || []).filter((row) => row.id !== item.id);
  user.items = [item, ...rest].slice(0, 2000);
}

function pendingCount(user) {
  const unsynced = (user.items || []).filter((item) => !item.synced).length;
  return unsynced + (user.pendingRemoves || []).length;
}

function cloud(method, pathname, { token, body, userAgent, withDevice = true } = {}) {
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
      // NAS 会拦非浏览器 UA；缺省勿用 bot 串，否则 bind 直接被拒
      "user-agent":
        userAgent ||
        "Mozilla/5.0 (PlayStation; PlayStation 5) AppleWebKit/605.1.15 (KHTML, like Gecko)",
    };
    if (token) headers["x-gamefun-license"] = token;
    if (withDevice && token) {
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

async function flush(user, req) {
  if (!user?.token) return "license_missing";
  const userAgent = req.headers["user-agent"];
  let warning = null;

  const removes = [...(user.pendingRemoves || [])];
  const still = [];
  for (let index = 0; index < removes.length; index += 1) {
    const gameId = removes[index];
    const result = await cloud("DELETE", `/api/favorites/${gameId}`, {
      token: user.token,
      userAgent,
    });
    if (result.ok || result.status === 404) continue;
    still.push(...removes.slice(index));
    user.pendingRemoves = still;
    if (result.status === 403) return result.data?.error || "license_invalid";
    warning = result.data?.error || "api_unavailable";
    break;
  }
  if (!still.length) user.pendingRemoves = [];

  const items = [...(user.items || [])];
  const next = [];
  for (let index = 0; index < items.length; index += 1) {
    const item = items[index];
    if (item.synced) {
      next.push(item);
      continue;
    }
    const result = await cloud("POST", "/api/favorites", {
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
    user.items = next;
    if (result.status === 403) return result.data?.error || "license_invalid";
    warning = warning || result.data?.error || "api_unavailable";
    break;
  }
  user.items = next;

  const listed = await cloud("GET", "/api/favorites", { token: user.token, userAgent });
  if (!listed.ok) return warning || listed.data?.error || "api_unavailable";
  rememberLicense(user, listed.data.license);
  const removed = new Set(user.pendingRemoves || []);
  const cloudGames = [];
  const cloudIds = new Set();
  for (const game of listed.data.games || []) {
    const id = Number(game.id);
    if (!id || removed.has(id)) continue;
    cloudIds.add(id);
    cloudGames.push(normalize(game, true));
  }
  const extras = (user.items || []).filter((item) => !item.synced && !cloudIds.has(item.id) && !removed.has(item.id));
  user.items = [...extras, ...cloudGames].slice(0, 2000);
  return warning;
}

function createClientRouter(dataFile) {
  const router = express.Router();
  // 头像 base64 需要更大一些
  router.use(express.json({ limit: "600kb" }));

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
    console.error("local favorites failed", error);
    if (!res.headersSent) res.status(500).json({ error: "favorite_store_failed" });
  };

  router.get("/debug", (_req, res) => {
    const device = ensureDevice();
    res.json({
      ok: true,
      edge: "node-bff",
      api_origin: getApiOrigin(),
      device_id: device.device_id,
      device_label: device.device_label,
    });
  });

  router.get("/api-origin", (_req, res) => {
    try {
      const boot = getBootstrapPublic();
      res.json({
        api_origin: boot.api_origin || getApiOrigin(),
        default_api_origin: boot.default_api_origin,
        configured: boot.configured,
      });
    } catch (error) {
      fail(res, error);
    }
  });

  router.put("/api-origin", (req, res) => {
    try {
      const originResult = setApiOrigin(req.body?.api_origin);
      if (!originResult.ok) {
        res.status(400).json({ error: originResult.error || "api_origin_invalid" });
        return;
      }
      res.json({ ok: true, api_origin: originResult.api_origin });
    } catch (error) {
      fail(res, error);
    }
  });

  router.get("/settings", (_req, res) => {
    try {
      const boot = getBootstrapPublic();
      const user = activeUser(readState(dataFile));
      res.json({
        api_origin: boot.api_origin || getApiOrigin(),
        token: user?.token || getLicenseToken() || "",
      });
    } catch (error) {
      fail(res, error);
    }
  });

  router.put("/settings", (req, res) => {
    withLock(async () => {
      const originResult = setApiOrigin(req.body?.api_origin);
      if (!originResult.ok) {
        return { status: 400, body: { error: originResult.error || "api_origin_invalid" } };
      }
      const token = cleanToken(req.body?.token);
      if (!token) {
        return {
          status: 200,
          body: { ok: true, ready: true, api_origin: originResult.api_origin, token: getLicenseToken() },
        };
      }
      // 设置页只做绑定，不同步收藏队列，避免 IP 不通或收藏很多时长时间卡住
      const device = ensureDevice();
      const bound = await cloud("POST", "/api/licenses/bind", {
        body: {
          token,
          device_id: device.device_id,
          device_token: device.device_token,
          device_label: device.device_label,
        },
        userAgent: req.headers["user-agent"],
        withDevice: false,
      });
      if (!bound.ok) {
        return {
          status: bound.status === 409 ? 409 : bound.status || 403,
          body: {
            error: bound.data?.error || "bind_failed",
            bound_device: bound.data?.bound_device || null,
            api_origin: originResult.api_origin,
          },
        };
      }
      const state = readState(dataFile);
      const user = upsertBoundUser(state, bound.data?.license || {}, token);
      user.deviceId = device.device_id;
      user.deviceToken = device.device_token;
      user.deviceLabel = device.device_label;
      writeState(dataFile, state);
      setLicenseToken(token);
      return {
        status: 200,
        body: {
          ok: true,
          ready: true,
          api_origin: originResult.api_origin,
          token,
        },
      };
    })
      .then((result) => {
        res.status(result.status).json(result.body);
      })
      .catch((error) => fail(res, error));
  });

  router.get("/bootstrap", (req, res) => {
    withLock(async () => {
      const boot = getBootstrapPublic();
      const state = readState(dataFile);
      const user = activeUser(state);
      const device = ensureDevice();
      const localReadyBody = () => ({
        ...boot,
        ready: true,
        bound: true,
        license: publicLicense(user, dataFile),
        device_id: device.device_id,
        warning: "upstream_rebind_skipped",
      });

      if (user?.token) {
        // 旧会话自动补绑定；上游超时/不可用时保留本机登录态，避免被误踢回 LoginGate
        const bound = await cloud("POST", "/api/licenses/bind", {
          body: {
            token: user.token,
            device_id: device.device_id,
            device_token: device.device_token,
            device_label: device.device_label,
          },
          userAgent: req.headers["user-agent"],
          withDevice: false,
        });
        if (bound.ok) {
          rememberLicense(user, bound.data?.license);
          user.deviceId = device.device_id;
          user.deviceToken = device.device_token;
          user.deviceLabel = device.device_label;
          writeState(dataFile, state);
          return {
            status: 200,
            body: {
              ...boot,
              ready: true,
              bound: true,
              license: publicLicense(user, dataFile),
              device_id: device.device_id,
            },
          };
        }
        const err = bound.data?.error || "api_unavailable";
        if (err === "license_bound_elsewhere") {
          state.activeLicenseId = null;
          writeState(dataFile, state);
          return {
            status: 200,
            body: {
              ...boot,
              ready: false,
              bound: false,
              license: null,
              error: "license_bound_elsewhere",
              message: "该 License 已在其他主机登录，请管理员解绑或更换 License",
            },
          };
        }
        if (
          err === "license_not_found" ||
          err === "license_invalid" ||
          err === "license_revoked" ||
          err === "license_expired" ||
          err === "device_token_invalid"
        ) {
          return {
            status: 200,
            body: {
              ...boot,
              ready: false,
              bound: false,
              license: null,
              error: err,
              message: "本地登录态已失效，请重新登录",
            },
          };
        }
        // api_unavailable / timeout / 其它瞬时错误：沿用本机会话
        return { status: 200, body: localReadyBody() };
      }
      return {
        status: 200,
        body: {
          ...boot,
          ready: false,
          bound: false,
          license: null,
        },
      };
    })
      .then((result) => {
        res.status(result.status).json(result.body);
      })
      .catch((error) => fail(res, error));
  });

  router.post("/login-preview", (req, res) => {
    withLock(async () => {
      const originResult = setApiOrigin(req.body?.api_origin);
      if (!originResult.ok) {
        return { status: 400, body: { error: originResult.error || "api_origin_invalid" } };
      }
      const token = cleanToken(req.body?.token);
      if (!token) return { status: 400, body: { error: "license_missing" } };
      const device = ensureDevice();
      const preview = await cloud("POST", "/api/licenses/login-preview", {
        body: {
          token,
          device_id: device.device_id,
          device_label: device.device_label,
        },
        userAgent: req.headers["user-agent"],
        withDevice: false,
      });
      if (!preview.ok) {
        const err = preview.data?.error || "preview_failed";
        const status =
          preview.status === 409 ? 409 : preview.status === 404 ? 404 : preview.status || 403;
        return {
          status,
          body: {
            error: err,
            message:
              err === "license_bound_elsewhere"
                ? "该 Token 已在其他主机登录，请管理员解绑后再试"
                : undefined,
            bound_device: preview.data?.bound_device || null,
            api_origin: originResult.api_origin,
            device_label: device.device_label,
          },
        };
      }
      return {
        status: 200,
        body: {
          ok: true,
          api_origin: originResult.api_origin,
          token,
          username: preview.data?.username || "",
          device_id: device.device_id,
          device_label: device.device_label || preview.data?.device_label || "",
          already_bound: !!preview.data?.already_bound,
          license: preview.data?.license || null,
        },
      };
    })
      .then((result) => {
        res.status(result.status).json(result.body);
      })
      .catch((error) => fail(res, error));
  });

  router.put("/bootstrap", (req, res) => {
    withLock(async () => {
      const originResult = setApiOrigin(req.body?.api_origin);
      if (!originResult.ok) {
        return { status: 400, body: { error: originResult.error || "api_origin_invalid" } };
      }
      const token = cleanToken(req.body?.token);
      if (!token) return { status: 400, body: { error: "license_missing" } };
      const device = ensureDevice();
      const bound = await cloud("POST", "/api/licenses/bind", {
        body: {
          token,
          device_id: device.device_id,
          device_token: device.device_token,
          device_label: device.device_label,
        },
        userAgent: req.headers["user-agent"],
        withDevice: false,
      });
      if (!bound.ok) {
        const err = bound.data?.error || "bind_failed";
        const status =
          bound.status === 409 ? 409 : bound.status === 404 ? 404 : bound.status || 403;
        return {
          status,
          body: {
            error: err,
            message:
              err === "license_bound_elsewhere"
                ? "该 License 已在其他主机登录，请管理员解绑后再试"
                : undefined,
            bound_device: bound.data?.bound_device || null,
            api_origin: originResult.api_origin,
          },
        };
      }
      const license = bound.data?.license || {};
      const state = readState(dataFile);
      const user = upsertBoundUser(state, license, token);
      user.deviceId = device.device_id;
      user.deviceToken = device.device_token;
      user.deviceLabel = device.device_label;
      const warning = await flush(user, req);
      writeState(dataFile, state);
      return {
        status: 200,
        body: {
          ready: true,
          bound: true,
          api_origin: originResult.api_origin,
          device_id: device.device_id,
          device_label: device.device_label,
          license: publicLicense(user, dataFile),
          games: user.items || [],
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

  router.get("/profile", (_req, res) => {
    try {
      const user = activeUser(readState(dataFile));
      if (!user?.token) {
        res.status(403).json({ error: "license_missing" });
        return;
      }
      res.json({ profile: publicProfile(user, dataFile) });
    } catch (error) {
      fail(res, error);
    }
  });

  router.put("/profile", (req, res) => {
    withLock(async () => {
      const state = readState(dataFile);
      const user = activeUser(state);
      if (!user?.token) return { status: 403, body: { error: "license_missing" } };

      if (Object.prototype.hasOwnProperty.call(req.body || {}, "avatar")) {
        const parsed = parseDataUrlImage(req.body.avatar);
        if (parsed.error) return { status: 400, body: { error: parsed.error } };
        const file = avatarFile(dataFile, user.licenseId);
        fs.mkdirSync(path.dirname(file), { recursive: true });
        if (parsed.empty) {
          try {
            fs.unlinkSync(file);
          } catch {
            /* ignore */
          }
        } else {
          fs.writeFileSync(file, parsed.buffer);
        }
        user.avatarVersion = Number(user.avatarVersion || 0) + 1;
        writeState(dataFile, state);
      }

      return { status: 200, body: { profile: publicProfile(user, dataFile) } };
    })
      .then((result) => {
        res.status(result.status).json(result.body);
      })
      .catch((error) => fail(res, error));
  });

  router.get("/profile/avatar", (_req, res) => {
    try {
      const user = activeUser(readState(dataFile));
      if (!user?.licenseId) {
        res.status(404).end();
        return;
      }
      const file = avatarFile(dataFile, user.licenseId);
      if (!fs.existsSync(file)) {
        res.status(404).end();
        return;
      }
      res.setHeader("Cache-Control", "private, max-age=60");
      res.type("image/jpeg");
      fs.createReadStream(file).pipe(res);
    } catch (error) {
      fail(res, error);
    }
  });

  router.get("/session", (_req, res) => {
    try {
      const user = activeUser(readState(dataFile));
      const boot = getBootstrapPublic();
      if (!user) {
        res.json({ bound: false, license: null, ready: false, ...boot });
        return;
      }
      res.json({
        bound: true,
        ready: Boolean(boot.configured),
        license: publicLicense(user, dataFile),
        ...boot,
      });
    } catch (error) {
      fail(res, error);
    }
  });

  router.put("/session", (req, res) => {
    withLock(async () => {
      if (req.body?.api_origin) {
        const originResult = setApiOrigin(req.body.api_origin);
        if (!originResult.ok) {
          return { status: 400, body: { error: originResult.error || "api_origin_invalid" } };
        }
      }
      const token = cleanToken(req.body?.token);
      if (!token) return { status: 400, body: { error: "license_missing" } };
      const device = ensureDevice();
      const bound = await cloud("POST", "/api/licenses/bind", {
        body: {
          token,
          device_id: device.device_id,
          device_token: device.device_token,
          device_label: device.device_label,
        },
        userAgent: req.headers["user-agent"],
        withDevice: false,
      });
      if (!bound.ok) {
        return {
          status: bound.status === 409 ? 409 : bound.status || 403,
          body: {
            error: bound.data?.error || "bind_failed",
            bound_device: bound.data?.bound_device || null,
          },
        };
      }
      const state = readState(dataFile);
      const user = upsertBoundUser(state, bound.data?.license || {}, token);
      user.deviceId = device.device_id;
      user.deviceToken = device.device_token;
      user.deviceLabel = device.device_label;
      const warning = await flush(user, req);
      writeState(dataFile, state);
      return {
        status: 200,
        body: {
          bound: true,
          ready: true,
          license: publicLicense(user, dataFile),
          device_id: device.device_id,
          games: user.items || [],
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

  router.delete("/session", (_req, res) => {
    withLock(async () => {
      const state = readState(dataFile);
      state.activeLicenseId = null;
      writeState(dataFile, state);
      return { status: 200, body: { bound: false, license: null, games: [] } };
    })
      .then((result) => {
        res.status(result.status).json(result.body);
      })
      .catch((error) => fail(res, error));
  });

  router.post("/reviews", (req, res) => {
    withLock(async () => {
      const state = readState(dataFile);
      const user = activeUser(state);
      if (!user?.token) return { status: 403, body: { error: "license_missing" } };
      const gameId = Number(req.body?.game_id);
      const rating = Number(req.body?.rating);
      if (!Number.isInteger(gameId) || gameId <= 0) {
        return { status: 400, body: { error: "game_id_required" } };
      }
      if (!Number.isInteger(rating) || rating < 1 || rating > 5) {
        return { status: 400, body: { error: "rating_invalid" } };
      }
      const body = clip(req.body?.body, 1000);
      const result = await cloud("POST", "/api/reviews", {
        token: user.token,
        userAgent: req.headers["user-agent"],
        body: { game_id: gameId, rating, body },
      });
      if (!result.ok) {
        return {
          status: result.status || 502,
          body: { error: result.data?.error || "review_failed" },
        };
      }
      rememberLicense(user, result.data?.license);
      writeState(dataFile, state);
      return { status: 200, body: { ...result.data, license: publicLicense(user, dataFile) } };
    })
      .then((result) => {
        res.status(result.status).json(result.body);
      })
      .catch((error) => fail(res, error));
  });

  router.get("/favorites", (req, res) => {
    withLock(async () => {
      const state = readState(dataFile);
      const user = activeUser(state);
      if (!user) {
        return { status: 200, body: { bound: false, license: null, games: [], pending: 0 } };
      }
      const warning = await flush(user, req);
      writeState(dataFile, state);
      return {
        status: 200,
        body: {
          bound: true,
          license: publicLicense(user, dataFile),
          games: user.items || [],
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

  router.get("/favorites/:gameId", (req, res) => {
    withLock(async () => {
      const gameId = Number(req.params.gameId);
      if (!Number.isInteger(gameId) || gameId <= 0) {
        return { status: 400, body: { error: "game_id_required" } };
      }
      const state = readState(dataFile);
      const user = activeUser(state);
      if (!user) {
        return { status: 200, body: { bound: false, favorited: false, license: null } };
      }
      const warning = await flush(user, req);
      writeState(dataFile, state);
      const favorited = (user.items || []).some((item) => item.id === gameId);
      return {
        status: 200,
        body: { bound: true, favorited, license: publicLicense(user, dataFile), warning },
      };
    })
      .then((result) => {
        res.status(result.status).json(result.body);
      })
      .catch((error) => fail(res, error));
  });

  router.post("/favorites", (req, res) => {
    withLock(() => addFavorite(dataFile, req))
      .then((result) => {
        res.status(result.status).json(result.body);
      })
      .catch((error) => fail(res, error));
  });

  router.delete("/favorites/:gameId", (req, res) => {
    withLock(() => removeFavorite(dataFile, req))
      .then((result) => {
        res.status(result.status).json(result.body);
      })
      .catch((error) => fail(res, error));
  });

  return router;
}

function upsertBoundUser(state, license, token) {
  const key = String(license.id);
  const prev = state.users[key] || {};
  const user = {
    licenseId: license.id,
    token,
    name: license.name || prev.name || "",
    tokenHint: license.token_hint || prev.tokenHint || "",
    status: license.status || prev.status || "active",
    statusLabel: license.status_label || prev.statusLabel || "",
    expiresAt: license.expires_at || prev.expiresAt || null,
    avatarVersion: prev.avatarVersion || 0,
    deviceLabel: prev.deviceLabel || "",
    deviceId: prev.deviceId || "",
    deviceToken: prev.deviceToken || "",
    items: Array.isArray(prev.items) ? prev.items : [],
    pendingRemoves: Array.isArray(prev.pendingRemoves) ? prev.pendingRemoves : [],
    wishItems: Array.isArray(prev.wishItems) ? prev.wishItems : [],
    pendingWishRemoves: Array.isArray(prev.pendingWishRemoves) ? prev.pendingWishRemoves : [],
  };
  state.users[key] = user;
  state.activeLicenseId = license.id;
  return user;
}

async function addFavorite(dataFile, req) {
  const state = readState(dataFile);
  const user = activeUser(state);
  if (!user?.token) return { status: 403, body: { error: "license_missing" } };
  const gameId = Number(req.body?.game_id);
  if (!Number.isInteger(gameId) || gameId <= 0) {
    return { status: 400, body: { error: "game_id_required" } };
  }
  const previousRemoves = [...(user.pendingRemoves || [])];
  user.pendingRemoves = previousRemoves.filter((id) => id !== gameId);
  const result = await cloud("POST", "/api/favorites", {
    token: user.token,
    userAgent: req.headers["user-agent"],
    body: { game_id: gameId },
  });
  if (result.ok && result.data?.game) {
    rememberLicense(user, result.data.license);
    upsertItem(user, normalize(result.data.game, true));
    writeState(dataFile, state);
    return {
      status: 200,
      body: {
        favorited: true,
        synced: true,
        game: (user.items || []).find((item) => item.id === gameId),
        license: publicLicense(user, dataFile),
      },
    };
  }
  if (result.status === 400 || result.status === 403 || result.status === 404) {
    user.pendingRemoves = previousRemoves;
    writeState(dataFile, state);
    return {
      status: result.status,
      body: { error: result.data?.error || "favorite_failed" },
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
  writeState(dataFile, state);
  return {
    status: 200,
    body: {
      favorited: true,
      synced: false,
      game: (user.items || []).find((item) => item.id === gameId),
      license: publicLicense(user, dataFile),
    },
  };
}

async function removeFavorite(dataFile, req) {
  const gameId = Number(req.params.gameId);
  if (!Number.isInteger(gameId) || gameId <= 0) {
    return { status: 400, body: { error: "game_id_required" } };
  }
  const state = readState(dataFile);
  const user = activeUser(state);
  if (!user?.token) return { status: 403, body: { error: "license_missing" } };
  const items = [...(user.items || [])];
  const previous = items.find((item) => item.id === gameId) || null;
  user.items = items.filter((item) => item.id !== gameId);
  if (previous?.synced) {
    user.pendingRemoves = Array.from(new Set([...(user.pendingRemoves || []), gameId]));
  }
  const result = await cloud("DELETE", `/api/favorites/${gameId}`, {
    token: user.token,
    userAgent: req.headers["user-agent"],
  });
  if (result.ok || result.status === 404) {
    user.pendingRemoves = (user.pendingRemoves || []).filter((id) => id !== gameId);
    rememberLicense(user, result.data?.license);
    writeState(dataFile, state);
    return { status: 200, body: { favorited: false, synced: true, license: publicLicense(user, dataFile) } };
  }
  if (result.status === 403) {
    user.items = items;
    user.pendingRemoves = (user.pendingRemoves || []).filter((id) => id !== gameId);
    writeState(dataFile, state);
    return { status: 403, body: { error: result.data?.error || "license_invalid" } };
  }
  writeState(dataFile, state);
  return { status: 200, body: { favorited: false, synced: false, license: publicLicense(user, dataFile) } };
}

export { createClientRouter };
