const ERROR_TEXT = {
  license_missing: "请先绑定 License",
  license_not_found: "License 不存在",
  license_revoked: "这个 License 已吊销",
  license_expired: "这个 License 已过期",
  license_invalid: "这个 License 无效",
  game_not_found: "没有找到这款游戏",
  api_unavailable: "云端暂不可用",
  game_id_required: "游戏编号无效",
  wishlist_store_failed: "本机心愿单暂时写不进去",
  wishlist_failed: "加入心愿单失败，请稍后重试",
};

export function wishlistErrorText(error) {
  const code = typeof error === "string" ? error : error?.payload?.error || error?.message;
  return ERROR_TEXT[code] || "操作失败，请稍后重试";
}
