/**
 * 封面落盘文件名：按图片地址命名（与 native http_edge.c / Node 边车同一套规则）。
 * 例：/images/ps5/covers/foo.jpg → a1b2c3d4_images_ps5_covers_foo.jpg
 */

function djb2hex(text) {
  let hash = 5381;
  for (let i = 0; i < text.length; i += 1) {
    hash = ((hash << 5) + hash + text.charCodeAt(i)) >>> 0;
  }
  return hash.toString(16).padStart(8, "0");
}

export function coverCacheName(src) {
  const url = String(src || "").trim();
  if (!url) return "";
  let pathname = url;
  try {
    if (/^https?:\/\//i.test(url)) {
      pathname = new URL(url).pathname || "";
    } else {
      const cut = pathname.search(/[?#]/);
      if (cut >= 0) pathname = pathname.slice(0, cut);
    }
  } catch {
    const cut = pathname.search(/[?#]/);
    if (cut >= 0) pathname = pathname.slice(0, cut);
  }
  pathname = pathname.replace(/^\/+/, "");
  let safe = pathname.replace(/[^A-Za-z0-9._-]+/g, "_").replace(/_+/g, "_");
  safe = safe.replace(/^_+|_+$/g, "");
  const extMatch = safe.match(/\.(jpe?g|png|webp|gif)$/i);
  const ext = extMatch ? extMatch[0] : "";
  if (safe.length > 160) {
    safe = `${safe.slice(0, Math.max(1, 160 - ext.length))}${ext}`;
  }
  if (!safe) safe = ext ? `cover${ext}` : "cover.jpg";
  return `${djb2hex(url)}_${safe}`;
}

export function coverCacheSrc(src) {
  const name = coverCacheName(src);
  return name ? `/cache/covers/${name}` : "";
}
