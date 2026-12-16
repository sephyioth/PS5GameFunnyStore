# 在 Debian 容器内用 ps5-payload-sdk 编译 GameFun_boot.elf
FROM debian:bookworm-slim

RUN apt-get update \
 && DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends \
      ca-certificates curl unzip build-essential clang llvm \
 && rm -rf /var/lib/apt/lists/*

ARG PS5_URL=http://192.168.1.10:31020
ENV PS5_URL=${PS5_URL}

WORKDIR /src
# 从宿主机挂载 SDK 与源码
ENV PS5_PAYLOAD_SDK=/sdk
WORKDIR /src/boot
CMD ["sh", "-c", "make clean all PS5_URL=\"$PS5_URL\" && cp -f GameFun_boot.elf /out/"]
