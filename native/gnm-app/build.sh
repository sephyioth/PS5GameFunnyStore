#!/usr/bin/env bash
# GameFun GNM P0 skeleton 构建(复用 gamefun-ps5-sdk Docker 镜像,惯例同 launcher/build.sh)
# 真机 ELF: out/GameFun_gnm_p0.elf;宿主冒烟: make host(不进 Docker)
set -euo pipefail

ROOT="$(cd "$(dirname "$0")" && pwd)"
# shellcheck disable=SC1091
source "$ROOT/../../../../server/scripts/lib.sh"
REPO_ROOT="$(cd "$ROOT/../../../.." && pwd)"
SDK="$(resolve_ps5_payload_sdk "$REPO_ROOT")" || exit 1
OUT="$ROOT/out"
mkdir -p "$OUT"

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
  -w /src \
  gamefun-ps5-sdk \
  -lc "
    set -e
    export PATH=/sdk/bin:/usr/bin:/bin
    export LLVM_CONFIG=/usr/bin/llvm-config-14

    /sdk/bin/prospero-clang -c -fPIC -O2 -Wall -o /tmp/gnm_p0.o main.c

    /usr/lib/llvm-14/bin/ld.lld -m elf_x86_64 -pie \
      -T/sdk/ldscripts/elf_x86_64.x --eh-frame-hdr \
      -z max-page-size=0x4000 -mllvm -emulated-tls --hash-style=gnu \
      --no-dynamic-linker \
      -o /out/GameFun_gnm_p0.elf \
      /sdk/target/lib/crt1.o /tmp/gnm_p0.o \
      -L/sdk/target/lib \
      -lc -lSceLibcInternal -lkernel_sys -lSceVideoOut -lScePad -lSceUserService
    printf '\\x09' | dd of=/out/GameFun_gnm_p0.elf bs=1 seek=7 count=1 conv=notrunc status=none
    file /out/GameFun_gnm_p0.elf
    llvm-readelf -d /out/GameFun_gnm_p0.elf | grep NEEDED || true
  "

echo "[build] out/GameFun_gnm_p0.elf ($(wc -c < "$OUT/GameFun_gnm_p0.elf") bytes)"
