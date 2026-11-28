# Super Mario Galaxy → PS3: host side

The game is Nebula 2's native Super Mario Galaxy (github.com/keepvaibin/nebula, pinned b3b075e, branch `ps3`
with the big-endian changes in `~/smg-ps3/ref/nebula`). This repository holds what the PS3 port adds around it.

- `host/headless_host.c` — NebulaHostServices with no window, GPU or sound: the big-endian test harness and the
  skeleton of the PS3 host. Reads `game.pak` (`NEBULA_PAK`), saves to `NEBULA_SAVES`.
- `compile_be.sh` — compiles Nebula's game module for big-endian powerpc64 with clang (the PS3's CPU model).

Data: `nebula-import import <extracted disc> --output <dir> --big-endian` (the importer from the `ps3` branch).

Run (QEMU user mode, toolchain unpacked in ~/smg-ps3/tools/cross):

    sh compile_be.sh
    clang++ --target=powerpc64-linux-gnu ... build-be/obj/*.o build-be/headless_host.o -o build-be/smg_nebula
    NEBULA_PAK=~/smg-ps3/content-be/game.pak qemu-ppc64 -L <sysroot> build-be/smg_nebula

Status (2026-11-10): boots through the Boot scene into the Game scene (File Select) and runs at 60 fps, headless.
