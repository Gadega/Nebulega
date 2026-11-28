#!/bin/sh
# Compile Nebula's game module for big-endian PPC64 (clang) to measure what breaks.
# Usage: compile_be.sh [nebula checkout] [out dir]
NEB=${1:-$HOME/smg-ps3/ref/nebula}; OUT=${2:-$HOME/smg-ps3/nebula-ps3/build-be}
X=$HOME/smg-ps3/tools/cross
export LD_LIBRARY_PATH=$X/usr/lib/x86_64-linux-gnu
mkdir -p $OUT/obj $OUT/log
P=$NEB/native/petari
export NEB OUT P X
COMMON="--target=powerpc64-linux-gnu --sysroot=$X --gcc-toolchain=$X/usr -O1 -gline-tables-only -fms-extensions -fno-strict-aliasing -fno-strict-float-cast-overflow -fno-math-errno -fno-stack-protector -fno-ms-compatibility -fno-delayed-template-parsing -ffp-contract=off -Wno-everything -Werror=return-type -Werror=pointer-to-int-cast -Werror=void-pointer-to-int-cast -Werror=int-to-pointer-cast -Werror=implicit-function-declaration -Werror=int-conversion -Werror=return-stack-address -D_GNU_SOURCE -DVERSION=1 -DRMGJ01=0 -DRMGE01=1 -DRMGP01=2 -DRMGK01=3 -DNEBULA_GAME_MODULE=1 -D_HAS_EXCEPTIONS=0 ${SMG_BE_DEFS} -I$NEB/native/math/include -I$P/include -I$NEB/native/include -include nebula_prelude.h"
CXXF="-std=gnu++17 -fno-rtti -fno-exceptions -fno-c++-static-destructors -fno-sized-deallocation -fno-aligned-allocation -fcheck-new -Wno-c++11-narrowing"
export COMMON CXXF
{ find $P/src/Game -name '*.cpp' -o -name '*.c'; ls $NEB/native/math/src/nebula_math.c $NEB/native/math/src/nebula_libm.c $NEB/native/math/src/nebula_libc.c; } > $OUT/sources.txt
xargs -P"$(nproc)" -I{} sh -c '
  src={}; b=$(echo ${src#$NEB/} | tr / _); o=$OUT/obj/$b.o; l=$OUT/log/$b.log
  extra=""; case $src in */AreaObj/AreaForm.cpp) extra="-g0" ;; */lumacore_fields.cpp) extra="-Xclang -fno-access-control" ;; */nebula_libc.c) extra="-fno-builtin -U_GNU_SOURCE" ;; */nebula_libm.c|*/nebula_math.c) extra="-fno-builtin" ;; esac
  case $src in *.c) clang -std=gnu11 $COMMON $extra -c "$src" -o "$o" >"$l" 2>&1 ;; *) clang++ $COMMON $CXXF $extra -c "$src" -o "$o" >"$l" 2>&1 ;; esac || echo "FAIL $src"' < $OUT/sources.txt > $OUT/fails.txt
echo "objects: $(ls $OUT/obj | wc -l) / $(wc -l < $OUT/sources.txt), failed: $(wc -l < $OUT/fails.txt)"
