#!/bin/sh
# Build the big-endian QEMU harness (host.c + render_core.c + render_soft.c with the game objects in build-be/obj) and
# run it: harness_be.sh [frames env...]. Linux PPC64 BE, no RSX: the software renderer; SMG_* env vars as in host.c.
set -e
cd "$(dirname "$0")"
N=$HOME/smg-ps3/ref/nebula; X=$HOME/smg-ps3/tools/cross
export LD_LIBRARY_PATH=$X/usr/lib/x86_64-linux-gnu
T="--target=powerpc64-linux-gnu --sysroot=$X --gcc-toolchain=$X/usr"
for f in host render_core render_soft debug audio mix_voice harness_stubs; do
    clang $T -O1 -g -std=gnu11 -D_GNU_SOURCE -w -Ihost -I$N/native/include -c host/$f.c -o build-be/$f.o
done
clang++ $T -O1 -std=gnu++17 -fno-exceptions -fno-rtti -w -Ihost -I$N/native/include -c host/shader_bridge.cpp -o build-be/shader_bridge.o
clang++ $T -B$X/usr/bin/powerpc64-linux-gnu- -o build-be/smg_nebula build-be/obj/*.o build-be/host.o build-be/render_core.o build-be/render_soft.o \
    build-be/debug.o build-be/audio.o build-be/mix_voice.o build-be/harness_stubs.o build-be/shader_bridge.o build-be/programs_vs.o build-be/programs_ps.o -lm -lpthread
echo built
