# GameFun GNM P0 skeleton
# 真机: 依赖 PS5_PAYLOAD_SDK(与 boot/launcher 同惯例); 宿主冒烟: make host

PS5_HOST ?= 192.168.1.10
PS5_PORT ?= 9021

ELF := GameFun_gnm_p0.elf
HOST_BIN := GameFun_gnm_p0_host

.PHONY: all clean deploy host

ifdef PS5_PAYLOAD_SDK
include $(PS5_PAYLOAD_SDK)/toolchain/prospero.mk

CFLAGS := -Wall -O2 -fPIC
CFLAGS += -fuse-ld=lld -nostartfiles -Wl,--no-dynamic-linker
CFLAGS += -lSceVideoOut -lScePad -lSceUserService -lkernel_sys -lc

all: $(ELF)

$(ELF): main.c
	$(CC) $(CFLAGS) -o $@ $^ $(PS5_SYSROOT)/lib/crt1.o

deploy: $(ELF)
	@python3 -c "import socket; d=open('$^','rb').read(); s=socket.create_connection(('$(PS5_HOST)',$(PS5_PORT)),10); s.sendall(d); s.close(); print('sent',len(d),'bytes to $(PS5_HOST):$(PS5_PORT)')"

else
all:
	@echo "PS5_PAYLOAD_SDK undefined — run 'make host' for logic smoke, or set SDK"
	@false
endif

host: $(HOST_BIN)

$(HOST_BIN): main.c
	$(CC) -Wall -O2 -DHOST_BUILD -o $@ $^

clean:
	rm -f $(ELF) $(HOST_BIN)
