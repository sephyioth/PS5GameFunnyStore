import http from "node:http";
import https from "node:https";
import { getApiOrigin, getDeviceHeaders } from "./runtime-config.js";

const GATEWAY_SECRET = process.env.GATEWAY_SECRET ?? "gamefun-local-gateway";

/** 与 proxy-backend 商店白名单对齐；管理面不得出现在此列表。 */
export const ALLOWED_PATHS = [
  /^\/api\/health$/,
  /^\/api\/platforms$/,
  /^\/api\/platforms\/[^/]+\/formats$/,
  /^\/api\/categories$/,
  /^\/api\/tag-groups$/,
  /^\/api\/tags$/,
  /^\/api\/taxonomy$/,
  /^\/api\/games$/,
  /^\/api\/games\/\d+$/,
  /^\/api\/games\/\d+\/download$/,
  /^\/api\/games\/\d+\/content\/manifest$/,
  /^\/api\/games\/\d+\/content\/file$/,
  /^\/api\/games\/\d+\/community$/,
  /^\/api\/games\/\d+\/reviews$/,
  /^\/api\/reviews$/,
  /^\/api\/downloads$/,
  /^\/api\/downloads\/\d+$/,
  /^\/api\/licenses\/verify$/,
  /^\/api\/licenses\/login-preview$/,
  /^\/api\/licenses\/bind$/,
  /^\/api\/play-activity$/,
  /^\/api\/orders$/,
  /^\/api\/favorites$/,
  /^\/api\/wishlists$/,
];

export function createApiProxy(allowedPaths) {
  return function apiProxy(req, res, next) {
    if (req.path.startsWith("/images/")) {
      forward(req, res);
      return;
    }
    if (!req.path.startsWith("/api")) {
      next();
      return;
    }
    if (!allowedPaths.some((pattern) => pattern.test(req.path))) {
      res.status(404).json({ error: "not_found" });
      return;
    }
    forward(req, res);
  };
}

const PROXY_TIMEOUT_MS = Number(process.env.API_PROXY_TIMEOUT_MS || 8000);

function forward(req, res) {
  const target = new URL(req.originalUrl, getApiOrigin());
  const transport = target.protocol === "https:" ? https : http;
  const headers = {
    ...req.headers,
    host: target.host,
    "x-gamefun-gateway": GATEWAY_SECRET,
    // NAS 会拦非浏览器 UA；缺省时用 PS5 WebView 同款，避免列表 403
    "user-agent":
      req.headers["user-agent"] ||
      "Mozilla/5.0 (PlayStation; PlayStation 5) AppleWebKit/605.1.15",
    ...getDeviceHeaders(),
  };
  const proxyReq = transport.request(
    {
      protocol: target.protocol,
      hostname: target.hostname,
      port: target.port,
      path: `${target.pathname}${target.search}`,
      method: req.method,
      headers,
      timeout: PROXY_TIMEOUT_MS,
    },
    (proxyRes) => {
      const responseHeaders = { ...proxyRes.headers };
      delete responseHeaders["transfer-encoding"];
      res.writeHead(proxyRes.statusCode || 502, responseHeaders);
      proxyRes.pipe(res);
    },
  );

  proxyReq.on("timeout", () => {
    proxyReq.destroy(new Error("proxy_timeout"));
  });
  proxyReq.on("error", () => {
    if (!res.headersSent) {
      res.status(502).json({ error: "api_unavailable" });
    }
  });
  req.pipe(proxyReq);
}
