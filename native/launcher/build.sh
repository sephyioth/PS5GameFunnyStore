#!/usr/bin/env bash
# Build GameFun launcher installer like ps5-web-file-manager (AppInstUtil, no DB edits).
# 先编 open_store.eboot（LaunchWebApp 全屏入口），再打进安装器。
set -euo pipefail

ROOT="$(cd "$(dirname "$0")" && pwd)"
# shellcheck disable=SC1091
source "$ROOT/../../../../server/scripts/lib.sh"
# launcher 在 client/ps5-client/native/launcher → 仓库根为 ../../../../
REPO_ROOT="$(cd "$ROOT/../../../.." && pwd)"
SDK="$(resolve_ps5_payload_sdk "$REPO_ROOT")" || exit 1
OUT="$ROOT/out"
ASSETS="$ROOT/assets"
# 默认 localhost edge（需先加载 GameFun_boot.elf）
STORE_URL="${STORE_URL:-http://127.0.0.1:31100/}"
TITLE_ID="${TITLE_ID:-GFNS00001}"

mkdir -p "$OUT" "$ASSETS"

# 从 resources/icons 同步官方 GameFun 图标（避免嵌入旧图）
ICON_SRC="$ROOT/../../resources/icons"
if [[ -f "$ICON_SRC/icon0.png" ]]; then
  cp -f "$ICON_SRC/icon0.png" "$ASSETS/icon0.png"
fi
if [[ -f "$ICON_SRC/icon0_1024.png" ]]; then
  cp -f "$ICON_SRC/icon0_1024.png" "$ASSETS/icon0_1024.png"
fi

if ! docker image inspect gamefun-ps5-sdk >/dev/null 2>&1; then
  docker build -t gamefun-ps5-sdk - <<'EOF'
FROM debian:bookworm-slim
RUN sed -i 's|deb.debian.org|mirrors.aliyun.com|g; s|security.debian.org|mirrors.aliyun.com|g' /etc/apt/sources.list.d/debian.sources \
 && apt-get update \
 && DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends \
      ca-certificates build-essential clang llvm lld file \
 && rm -rf /var/lib/apt/lists/*
ENV LLVM_CONFIG=/usr/bin/llvm-config-14
EOF
fi

docker run --rm --entrypoint /bin/bash \
  -e LLVM_CONFIG=/usr/bin/llvm-config-14 \
  -v "$SDK:/sdk:ro" \
  -v "$ROOT:/src" \
  -v "$OUT:/out" \
  -v "$ASSETS:/assets" \
  -w /src \
  gamefun-ps5-sdk \
  -lc "
    set -e
    export PATH=/sdk/bin:/usr/bin:/bin
    export LLVM_CONFIG=/usr/bin/llvm-config-14

    # 1) 主页图标 eboot：LaunchWebApp（全屏 WebApp 壳）
    /sdk/bin/prospero-clang -c -fPIC -O2 -Wall \
      -DSTORE_URL=\\\"$STORE_URL\\\" \
      -o /tmp/open_store.o open_store.c
    /usr/lib/llvm-14/bin/ld.lld -m elf_x86_64 -pie \
      -T/sdk/ldscripts/elf_x86_64.x --eh-frame-hdr \
      -z max-page-size=0x4000 -mllvm -emulated-tls --hash-style=gnu \
      --no-dynamic-linker \
      -o /assets/eboot.bin \
      /sdk/target/lib/crt1.o /tmp/open_store.o \
      -L/sdk/target/lib \
      -lc -lkernel_web -lkernel_sys -lSceLibcInternal -lSceNet \
      -lSceSystemService -lSceUserService
    printf '\\x09' | dd of=/assets/eboot.bin bs=1 seek=7 count=1 conv=notrunc status=none
    cp -a /assets/eboot.bin /out/GameFun_open_store.elf
    file /assets/eboot.bin

    # 2) 安装器（写入 param/icon/eboot + AppInstUtil）
    /sdk/bin/prospero-clang -c -fPIC -O2 -Wall \
      -DTITLE_ID=\\\"$TITLE_ID\\\" -DSTORE_URL=\\\"$STORE_URL\\\" \
      -o /tmp/app_installer.o app_installer.c

    /usr/lib/llvm-14/bin/ld.lld -m elf_x86_64 -pie \
      -T/sdk/ldscripts/elf_x86_64.x --eh-frame-hdr \
      -z max-page-size=0x4000 -mllvm -emulated-tls --hash-style=gnu \
      --no-dynamic-linker \
      -o /out/GameFun_launcher_install.elf \
      /sdk/target/lib/crt1.o /tmp/app_installer.o \
      -L/sdk/target/lib \
      -lc -lkernel_web -lkernel_sys -lSceLibcInternal -lSceNet \
      -lSceIpmi -lSceAppInstUtil -lSceUserService

    printf '\\x09' | dd of=/out/GameFun_launcher_install.elf bs=1 seek=7 count=1 conv=notrunc status=none
    file /out/GameFun_launcher_install.elf
    llvm-readelf -d /out/GameFun_launcher_install.elf | grep NEEDED || true
  "

echo "[build] eboot  → $ASSETS/eboot.bin ($(wc -c < "$ASSETS/eboot.bin") bytes)"
echo "[build] install→ $OUT/GameFun_launcher_install.elf ($(wc -c < "$OUT/GameFun_launcher_install.elf") bytes)"
