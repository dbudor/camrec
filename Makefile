# MinGW build (same toolchain as Peon2k). On a machine without MinGW: ./build.sh (clang + lld).
CC      = mingw32-gcc
CFLAGS  = -O2 -march=i486 -Wall -Wextra -ffreestanding -fno-builtin -fno-stack-protector
LDFLAGS = -s -shared -nostdlib -nostartfiles -Wl,-e,_DllMainCRTStartup@12 -Wl,--enable-stdcall-fixup
LIBS    = -lkernel32 -lws2_32

all: camrec.w2p

camrec.w2p: camrec.o
	$(CC) $(LDFLAGS) -o $@ $^ $(LIBS)

clean:
	$(RM) camrec.o camrec.w2p
