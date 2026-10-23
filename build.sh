#!/bin/sh
# Builds camrec.w2p with clang + lld (no MinGW needed): freestanding i686 DLL, import libs from the .def files.
set -e
cd "$(dirname "$0")"
LLVM=${LLVM:-/opt/homebrew/opt/llvm/bin}
mkdir -p build
for d in kernel32 ws2_32; do "$LLVM/llvm-dlltool" -m i386 -k -d $d.def -l build/$d.lib; done
"$LLVM/clang" --target=i686-pc-windows-msvc -O2 -march=i486 -ffreestanding -fno-builtin -fno-stack-protector \
  -Wall -Wextra -c camrec.c -o build/camrec.o
"${LLD_LINK:-/opt/homebrew/opt/lld/bin/lld-link}" /dll /nologo /nodefaultlib /entry:DllMainCRTStartup /base:0x68900000 /fixed:no \
  /safeseh:no /opt:ref /out:camrec.w2p build/camrec.o build/kernel32.lib build/ws2_32.lib
rm -f camrec.lib
ls -l camrec.w2p
