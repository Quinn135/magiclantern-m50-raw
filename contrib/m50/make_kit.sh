#!/bin/bash
# Builds the M50-TOOLS kit (convert / render / phone sound on any PC) into OUT (default ./M50-TOOLS):
# a portable static mlvcrx, its self-contained source, the Python tools, README and trip guide.
#   contrib/m50/make_kit.sh [OUT]        then copy OUT to the card root / a USB stick
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"; ROOT="$HERE/../.."
OUT="${1:-M50-TOOLS}"; mkdir -p "$OUT/mlvcrx-src"
gcc -O3 -march=x86-64-v2 -std=gnu99 -c -o "$OUT/crx_m50.o" "$ROOT/modules/raw_video/mlv_play/crx_m50.c"
g++ -O3 -march=x86-64-v2 -std=c++17 -pthread -static -o "$OUT/mlvcrx" "$HERE/mlvcrx/mlvcrx.cpp" "$OUT/crx_m50.o" 2>/dev/null
rm -f "$OUT/crx_m50.o"
cp "$HERE"/{m50kit.py,rawgrade.py,audiosync.py,TRIP.md} "$OUT/"
cp "$HERE/kit-README.txt" "$OUT/README.txt"
cp "$HERE"/mlvcrx/{mlvcrx.cpp,crx_libraw.cpp,crx_shim.h} "$ROOT"/modules/raw_video/mlv_play/crx_m50.{c,h} "$OUT/mlvcrx-src/"
sed -i 's#"../../../modules/raw_video/mlv_play/crx_m50.h"#"crx_m50.h"#' "$OUT/mlvcrx-src/mlvcrx.cpp"
cat > "$OUT/mlvcrx-src/Makefile" <<'MK'
# mlvcrx: EOS M50 lossless (CRX) MLV -> uncompressed MLV / CinemaDNG
CXX ?= c++
CC ?= cc
mlvcrx: mlvcrx.cpp crx_libraw.cpp crx_shim.h crx_m50.c crx_m50.h
	$(CC) -O3 -std=gnu99 -c -o crx_m50.o crx_m50.c
	$(CXX) -O3 -std=c++17 -pthread -o $@ mlvcrx.cpp crx_m50.o
	rm -f crx_m50.o
MK
echo "kit in $OUT"
