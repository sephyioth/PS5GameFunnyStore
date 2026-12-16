# PS5: require PS5_PAYLOAD_SDK. Host smoke: make host

PS5_HOST ?= 192.168.1.10
PS5_PORT ?= 9021
GAMEFUN_ROOT ?= /data/homebrew/GameFunStore
GAMEFUN_HTTP_PORT ?= 31020
API_ORIGIN ?= http://192.168.1.10:5001

ELF := GameFun_boot.elf
HOST_BIN := GameFun_boot_host
SRCS := main.c http_edge.c store_embed.c

.PHONY: all clean deploy install-native host

ifdef PS5_PAYLOAD_SDK
include $(PS5_PAYLOAD_SDK)/toolchain/prospero.mk

CFLAGS := -Wall -O2 -fPIC
CFLAGS += -DGAMEFUN_ROOT='"$(GAMEFUN_ROOT)"'
CFLAGS += -DGAMEFUN_HTTP_PORT=$(GAMEFUN_HTTP_PORT)
CFLAGS += -DGAMEFUN_DEFAULT_API_ORIGIN='"$(API_ORIGIN)"'
CFLAGS += -lSceSystemService -lSceUserService
CFLAGS += -fuse-ld=lld -nostartfiles -Wl,--no-dynamic-linker

all: $(ELF)

$(ELF): $(SRCS) http_edge.h gamefun_config.h
	$(CC) $(CFLAGS) -o $@ $(SRCS) $(PS5_SYSROOT)/lib/crt1.o

deploy: $(ELF)
	@if command -v socat >/dev/null 2>&1; then \
	  $(PS5_DEPLOY) -h $(PS5_HOST) -p $(PS5_PORT) $^; \
	else \
	  python3 -c "import socket; d=open('$^','rb').read(); s=socket.create_connection(('$(PS5_HOST)',$(PS5_PORT)),10); s.sendall(d); s.close(); print('sent',len(d),'bytes to $(PS5_HOST):$(PS5_PORT)')"; \
	fi

install-native: $(ELF)
	cp -a $(ELF) ../eboot.bin
	@echo "installed ../eboot.bin"
else
all:
	@echo "PS5_PAYLOAD_SDK undefined — use: make host   or set SDK and rebuild"
	@false
endif

host: $(HOST_BIN)

$(HOST_BIN): $(SRCS) http_edge.h gamefun_config.h
	$(CC) -Wall -O2 -DHOST_BUILD \
	  -DGAMEFUN_ROOT='"./GameFunStore"' \
	  -DGAMEFUN_HTTP_PORT=$(GAMEFUN_HTTP_PORT) \
	  -DGAMEFUN_DEFAULT_API_ORIGIN='"$(API_ORIGIN)"' \
	  -o $@ $(SRCS)

clean:
	rm -f $(ELF) $(HOST_BIN)
