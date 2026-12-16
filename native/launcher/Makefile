PS5_HOST ?= 192.168.1.10
PS5_PORT ?= 9021
STORE_URL ?= http://192.168.1.10:31020/
TITLE_ID  ?= GFNS00001

ifndef PS5_PAYLOAD_SDK
  $(error PS5_PAYLOAD_SDK is undefined)
endif

include $(PS5_PAYLOAD_SDK)/toolchain/prospero.mk

ELF := GameFun_launcher_install.elf
CFLAGS := -Wall -O2 -fPIC
CFLAGS += -DTITLE_ID='"$(TITLE_ID)"' -DSTORE_URL='"$(STORE_URL)"'
CFLAGS += -lSceAppInstUtil -lSceIpmi -lSceUserService -lSceSystemService
CFLAGS += -fuse-ld=lld -nostartfiles -Wl,--no-dynamic-linker

.PHONY: all clean deploy

all: $(ELF)

$(ELF): install_launcher.c icon0.S
	$(CC) $(CFLAGS) -o $@ $^ $(PS5_SYSROOT)/lib/crt1.o

clean:
	rm -f $(ELF)

deploy: $(ELF)
	python3 -c "import socket; d=open('$^','rb').read(); s=socket.create_connection(('$(PS5_HOST)',$(PS5_PORT)),10); s.sendall(d); s.close(); print('sent',len(d))"
