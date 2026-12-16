#!/usr/bin/env bash
# GameFun PS5 客户端 · 单 ELF 打包（开源入口）
# 参考仓库根目录 package-ps5-client.sh / deploy-ps5-client.sh
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"
LOCAL_DIST="$SCRIPT_DIR/dist/ps5"

# 优先调用仓库统一打包脚本，保证与 CI / deploy 一致
ROOT_PKG="$REPO_ROOT/package-ps5-client.sh"
if [[ ! -f "$ROOT_PKG" ]]; then
  echo "ERROR: 未找到 $ROOT_PKG（请在 GameFun / GameHarder 仓库根目录结构下执行）" >&2
  exit 1
fi

# 产物同时落到：仓库 dist/ps5/ 与本目录 dist/ps5/
export OUT_DIR="${OUT_DIR:-$REPO_ROOT/dist/ps5}"
bash "$ROOT_PKG" "$@"

mkdir -p "$LOCAL_DIST"
shopt -s nullglob
copied=0
for f in "$OUT_DIR"/GameFunStore_v*.elf "$OUT_DIR"/GameHarderStore_v*.elf; do
  [[ -f "$f" ]] || continue
  cp -f "$f" "$LOCAL_DIST/"
  echo "==> 已同步到 ps5-client/dist/ps5/$(basename "$f")"
  copied=1
done
shopt -u nullglob

if [[ "$copied" -eq 0 ]]; then
  echo "WARN: 未在 $OUT_DIR 找到 GameFunStore_v*.elf，跳过 ps5-client/dist 同步" >&2
fi

echo ""
echo "PS5 ELF 打包完成。"
echo "  仓库: $OUT_DIR"
echo "  开源目录: $LOCAL_DIST"
echo ""
echo "部署到真机可继续："
echo "  API_ORIGIN=http://<nas-ip>:31021 $REPO_ROOT/deploy-ps5-client.sh"
