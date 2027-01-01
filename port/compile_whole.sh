#!/bin/sh
# compile_whole.sh [nebula dir]: the whole game as one module. Every source is compiled to LLVM bitcode (build-ps3-lto,
# SMG_GAME_CFLAGS=-flto), linked into one module (llvm-link, tools/llvm-extra) and optimised and compiled as one: calls
# across files can be inlined (the game is thousands of small functions calling each other across files, and a call
# costs the PPU dearly). The three maths files stay as they are (compiled with -fno-builtin). Output: build-ps3-whole/obj.
HERE=$(cd "$(dirname "$0")" && pwd)
if [ -d "$HERE/../nebula/native" ]; then DEFNEB=$(cd "$HERE/../nebula" && pwd); else DEFNEB=$HOME/smg-ps3/ref/nebula; fi
NEB=${1:-${NEBULA_DIR:-$DEFNEB}}
PS3=${PS3DEV:-/usr/local/ps3dev}
S=$PS3/ppu/powerpc64-ps3-elf; G=$PS3/ppu/lib/gcc/powerpc64-ps3-elf/7.2.0
P=$NEB/native/petari
X=$(ls -d $HERE/../tools/llvm-extra/*/bin | head -1)
export PATH=$HERE/../tools/llvm/LLVM-21.1.8-Linux-X64/bin:$PATH
set -e
SMG_GAME_CFLAGS="-flto" sh $HERE/compile_ps3.sh "$NEB" $HERE/build-ps3-lto ${SMG_SOURCES:+} | tail -1
[ -s $HERE/build-ps3-lto/fails.txt ] && { cat $HERE/build-ps3-lto/fails.txt; exit 1; }
W=$HERE/build-ps3-whole; mkdir -p $W/obj
ls $HERE/build-ps3-lto/obj/*.o | grep -v 'nebula_libc.c.o\|nebula_libm.c.o\|nebula_math.c.o' > $W/list.txt
$X/llvm-link @$W/list.txt -o $W/game.bc
eval "$(grep '^COMMON=' $HERE/compile_ps3.sh | sed 's/\$SMG_GAME_CFLAGS//')"
# The functions the game thread spends its time in (tools/hot_functions.csv: from a profile build's samples in
# Honeyhive, ~/smg-work/tools/hotlist.py) are marked inlinehint; the rest is inlined sparingly. Measured 2026-12-20 in
# Honeyhive, game step / program text (the program must stay near 13.2 MB: Freezeflame runs out of memory otherwise):
#   separate files 17.6 ms / 13.2 MB; whole, compiler's own threshold (225): 16.5 / 17.0; 75: 16.5 / 14.0;
#   60: 16.7 / 13.1; 40: 16.7 / 12.5; -Os: 16.8 / 12.9; -O3: 16.3 / 18.4; 500: does not start;
#   hot functions marked, threshold 60: 16.4 / 13.3; 50 with hint 800: 16.1 / 13.8; 30 with hint 1200: 16.1 / 13.5 (this).
$X/opt -passes=forceattrs -forceattrs-csv-path=$HERE/tools/hot_functions.csv $W/game.bc -o $W/game_hot.bc
clang $COMMON ${SMG_WHOLE_CFLAGS:--mllvm -inline-threshold=30 -mllvm -inlinehint-threshold=1200} -c $W/game_hot.bc -o $W/obj/game.o
for f in nebula_libc nebula_libm nebula_math; do cp $HERE/build-ps3-cpu/obj/native_math_src_$f.c.o $W/obj/; done
ls -la $W/obj
