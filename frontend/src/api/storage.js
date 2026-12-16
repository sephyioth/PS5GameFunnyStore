export function formatGb(value) {
  const number = Number(value);
  if (!Number.isFinite(number) || number < 0) return "—";
  if (number >= 100) return `${Math.round(number)} GB`;
  if (number >= 10) return `${number.toFixed(1)} GB`;
  return `${number.toFixed(2)} GB`;
}

/** 下载速度：bps → 可读字符串 */
export function formatSpeed(bps) {
  const n = Number(bps);
  if (!Number.isFinite(n) || n < 256) return "";
  const mbps = n / (1024 * 1024);
  if (mbps >= 100) return `${Math.round(mbps)} MB/s`;
  if (mbps >= 10) return `${mbps.toFixed(1)} MB/s`;
  if (mbps >= 1) return `${mbps.toFixed(2)} MB/s`;
  if (mbps >= 0.1) return `${mbps.toFixed(2)} MB/s`;
  const kbps = n / 1024;
  return `${kbps >= 10 ? Math.round(kbps) : kbps.toFixed(1)} KB/s`;
}

/** 剩余时间：秒 → 可读字符串 */
export function formatEta(seconds) {
  const s = Math.ceil(Number(seconds));
  if (!Number.isFinite(s) || s <= 0) return "";
  if (s < 60) return `约 ${s} 秒`;
  const m = Math.floor(s / 60);
  const rem = s % 60;
  if (m < 60) return rem > 0 ? `约 ${m} 分 ${rem} 秒` : `约 ${m} 分钟`;
  const h = Math.floor(m / 60);
  const min = m % 60;
  return min > 0 ? `约 ${h} 小时 ${min} 分` : `约 ${h} 小时`;
}

export function formatBytesShort(bytes) {
  const n = Number(bytes);
  if (!Number.isFinite(n) || n < 0) return "—";
  if (n >= 1024 ** 3) return formatGb(n / 1024 ** 3);
  if (n >= 1024 ** 2) {
    const mb = n / 1024 ** 2;
    return mb >= 100 ? `${Math.round(mb)} MB` : `${mb.toFixed(1)} MB`;
  }
  if (n >= 1024) return `${Math.round(n / 1024)} KB`;
  return `${Math.round(n)} B`;
}

/** 旧边车可能缺 selectable；有容量即视为可选 */
export function targetSelectable(target) {
  if (!target) return false;
  if (target.selectable === true) return true;
  if (target.selectable === false) return false;
  return !!target.present && (Number(target.free_bytes) > 0 || Number(target.free_gb) > 0);
}

export function usageLabel(target) {
  if (!target?.present) return "未检测到";
  return `已用 ${formatGb(target.used_gb)} / ${formatGb(target.total_gb)} · 剩余 ${formatGb(target.free_gb)}`;
}

export function usagePercent(target) {
  if (!target?.present || !target.total_bytes) return 0;
  return Math.min(100, Math.round(Number(target.used_ratio || 0) * 100));
}

export function targetHasSpace(target, needMb) {
  if (!targetSelectable(target)) return false;
  const need = Number(needMb) || 0;
  if (need <= 0) return true;
  const needBytes = need * 1024 * 1024;
  const freeBytes = Number(target.free_bytes);
  if (Number.isFinite(freeBytes) && freeBytes > 0) return freeBytes >= needBytes;
  const freeGb = Number(target.free_gb);
  if (Number.isFinite(freeGb) && freeGb > 0) return freeGb * 1024 >= need;
  return false;
}

export function statusLabel(status) {
  return (
    {
      queued: "排队中",
      downloading: "下载中",
      paused: "已暂停",
      waiting_channel: "等待下载通道",
      failed: "失败",
      done: "已完成",
      cancelled: "已取消",
    }[status] || status || "未知"
  );
}

/** 仅已下载且安装成功的任务可从队列清除 */
export function isClearableDownload(item) {
  if (!item || item.status !== "done") return false;
  if (item.install_ok === true) return true;
  if (item.install_ok === false) return false;
  const msg = String(item.install_message || "");
  if (/本体已安装/.test(msg)) return true;
  if (/失败|无法|不存在|failed/i.test(msg)) return false;
  if (/已安装|已就位|已迁移|下载完成/.test(msg)) return true;
  return !msg;
}

/** 未完成任务可取消：停下载并清理临时文件/半成品目录 */
export function isCancellableDownload(item) {
  if (!item) return false;
  return ["queued", "downloading", "paused", "waiting_channel", "failed"].includes(item.status);
}

/** 本体已装上，但 DLC/插件有失败记录 */
export function hasAddonInstallFailure(item) {
  if (!item || item.status !== "done") return false;
  if (item.install_ok === false) return false;
  const reason = String(item.addon_fail_reason || "").trim();
  const paths = String(item.addon_fail_paths || "").trim();
  return !!(reason || paths);
}

export function statusLabelForItem(item) {
  if (hasAddonInstallFailure(item)) return "已完成·附加待装";
  return statusLabel(item?.status);
}
