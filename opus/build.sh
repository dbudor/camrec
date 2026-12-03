#!/bin/sh
# Builds camrec-opus.exe (i686 Windows, MinGW, static: no DLLs) and, for the tests, camrec-opus-native (this machine)
# from libopus 1.5.2 sources: OPUS_SRC, else ./opus-1.5.2 (downloaded once and checked against its SHA-256).
# Plain C (float build, no SSE / no runtime CPU detection: one code path on every PC).
set -e
cd "$(dirname "$0")"
VER=1.5.2 SHA=65c1d2f78b9f2fb20082c38cbe47c951ad5839345876e46941612ee87f9a7ce1
SRC=${OPUS_SRC:-opus-$VER}
if [ ! -d "$SRC" ]; then
  curl -sSfLO "https://downloads.xiph.org/releases/opus/opus-$VER.tar.gz"
  echo "$SHA  opus-$VER.tar.gz" | shasum -a 256 -c -
  tar xzf "opus-$VER.tar.gz" && rm "opus-$VER.tar.gz"
fi
# the source lists of the float build, from libopus's own .mk files
files=$(cd "$SRC" && for v in CELT_SOURCES SILK_SOURCES SILK_SOURCES_FLOAT OPUS_SOURCES OPUS_SOURCES_FLOAT; do
  for mk in celt_sources.mk silk_sources.mk opus_sources.mk; do
    awk -v v="$v" '$1 == v && $2 == "=" { on = 1; next } on { for (i = 1; i <= NF; i++) if ($i != "\\") print $i; if ($NF != "\\") on = 0 }' "$mk"
  done
done)
DEFS="-DOPUS_BUILD -DUSE_ALLOCA -DHAVE_LRINTF -DHAVE_LRINT -DPACKAGE_VERSION=\"1.5.2\""
INC="-I$SRC/include -I$SRC/celt -I$SRC/silk -I$SRC/silk/float -I$SRC/src"
mkdir -p build
build() {   # $1 compiler, $2 output, $3 extra flags
  objs=""
  for f in $files; do o=build/$2-$(echo "$f" | tr / _).o; objs="$objs $o"; [ "$o" -nt "$SRC/$f" ] || $1 -O2 -w $DEFS $INC $3 -c "$SRC/$f" -o "$o"; done
  $1 -O2 -Wall -Wextra $INC $3 camrec_opus.c $objs -o "$2" $4
}
build "${MINGW_CC:-i686-w64-mingw32-gcc}" camrec-opus.exe "-march=i686 -mfpmath=387 -mcrtdll=msvcrt-os" "-static -s"
build "${CC:-cc}" camrec-opus-native "" "-lm"
ls -l camrec-opus.exe camrec-opus-native
