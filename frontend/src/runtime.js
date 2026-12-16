/** 是否在 PS5 WebApp / Modal Browser 中运行（PC 浏览器为 false）。 */
export function isPs5Runtime() {
  if (typeof navigator === "undefined") return false;
  const ua = String(navigator.userAgent || "");
  return /PlayStation/i.test(ua) || /Prospero/i.test(ua);
}
