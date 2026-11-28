#!/bin/sh
# Compile Nebula's game module for the PS3 (PSL1GHT): clang targeting the PPU's ABI (64-bit ELFv1, big-endian,
# 64-bit long double) against PSL1GHT's newlib and GCC 7.2's libstdc++ headers. ppu-g++ links the result.
NEB=${1:-$HOME/smg-ps3/ref/nebula}; OUT=${2:-$HOME/smg-ps3/nebula-ps3/build-ps3-cpu}
PS3=${PS3DEV:-/usr/local/ps3dev}
S=$PS3/ppu/powerpc64-ps3-elf; G=$PS3/ppu/lib/gcc/powerpc64-ps3-elf/7.2.0
mkdir -p $OUT/obj $OUT/log
P=$NEB/native/petari
export NEB OUT P
COMMON="--target=powerpc64-unknown-elf -mcpu=ppc64 -maltivec -mno-vsx -mlong-double-64 -fno-pic -O2 -gline-tables-only -gdwarf-4 -fno-use-init-array -ffunction-sections -fdata-sections -nostdinc -isystem $HOME/smg-ps3/nebula-ps3/include-ps3 -isystem $G/include -isystem $G/include-fixed -isystem $S/include -isystem $PS3/ppu/include -D__PPU__ -fms-extensions -fno-strict-aliasing -fno-strict-float-cast-overflow -fno-math-errno -fno-stack-protector -fno-ms-compatibility -fno-delayed-template-parsing -ffp-contract=off -Wno-everything -Werror=return-type -Werror=pointer-to-int-cast -Werror=void-pointer-to-int-cast -Werror=int-to-pointer-cast -Werror=implicit-function-declaration -Werror=int-conversion -Werror=return-stack-address -DVERSION=1 -DRMGJ01=0 -DRMGE01=1 -DRMGP01=2 -DRMGK01=3 -DNEBULA_GAME_MODULE=1 -D_HAS_EXCEPTIONS=0 -DNEBULA_PS3=1 -DNEBULA_LAZY_ARCHIVES=1 -I$NEB/native/math/include -I$P/include -I$NEB/native/include -include nebula_prelude.h $SMG_GAME_CFLAGS"
CXXINC="-nostdinc++ -isystem $S/include/c++/7.2.0 -isystem $S/include/c++/7.2.0/powerpc64-ps3-elf"
CXXF="-D_GLIBCXX11_USE_C99_STDIO -std=gnu++17 -fno-rtti -fno-exceptions -fno-c++-static-destructors -fno-sized-deallocation -fno-aligned-allocation -fcheck-new -Wno-c++11-narrowing"
export COMMON CXXF CXXINC

set -e
clang++ $CXXINC $COMMON $CXXF -c "$NEB/native/petari/src/Game/Render/Clip.cpp" -o "$OUT/obj/native_petari_src_Game_Render_Clip.cpp.o"
clang++ $CXXINC $COMMON $CXXF -c "$NEB/native/petari/src/Game/Render/Transform.cpp" -o "$OUT/obj/native_petari_src_Game_Render_Transform.cpp.o"
clang++ $CXXINC $COMMON $CXXF -c "$NEB/native/petari/src/Game/Animation/XanimeCore.cpp" -o "$OUT/obj/native_petari_src_Game_Animation_XanimeCore.cpp.o"
