# HANDOFF: Super Mario Galaxy native PS3 port (read this first)

Written 2026-11-15 by Claude, handing over to another agent (Codex). This file is the state of the work, the rules the
user set, and the open problems. Read it all before you change anything.

---

## 0. Rules from the user (do not break these)

1. **Never launch RPCS3.** The user uses it for other things. Don't run `run_rpcs3.sh`, `shot_rpcs3_run.sh` or `rpcs3.exe`.
   You may *read* files RPCS3 left behind (e.g. `C:\Users\<user>\Desktop\RPCS3\dev_hdd0\game\SMGP00001\USRDIR\smg.log`).
2. **All testing is on the user's real PS3 (HEN).** You build; the user copies the EBOOT and plays; the user sends back logs.
3. **Hand-off format for a test build:** copy `build-ps3/EBOOT.BIN` to
   `C:\Users\<user>\Desktop\Mario galaxy ps3\EBOOT.BIN` (WSL path `/mnt/c/Users/<user>/Desktop/Mario galaxy ps3/EBOOT.BIN`).
   The user FTPs it over `/dev_hdd0/game/SMGP00001/USRDIR/EBOOT.BIN`. A new PKG is only needed when PARAM.SFO/icon change.
4. **Logs come back** as `smg.log` and `smg_steps.txt`, usually in `C:\Users\<user>\Desktop\New folder (13)\`
   (WSL: `/mnt/c/Users/<user>/Desktop/New folder (13)/`). The user pastes their Windows paths.
5. **Reuse before inventing.** Check how these already solved a problem before writing your own:
   - Ship of Gadeguion (the user's own working OoT PS3 port): https://github.com/Gadega/ship-of-gadeguion (read on GitHub,
     not local zips). Useful: `ps3_platform/source/fast3d_rsx_ps3.c` (RSX backend, fences via REF register),
     `ps3_newlib_lock.c`, `ps3_sbrk_fixed.c`, `ps3_game_heaps.c`, `ps3_spu_audio.c`.
   - Nebula (the PC port we are built on): https://github.com/keepvaibin/nebula
   - RPCS3 source for how Sony's libs behave, e.g. `rpcs3/Emu/Cell/Modules/cellGcmSys.cpp` (cellGcmCallback).
6. **Be efficient, one step at a time.** The user wants steady progress with a clear explanation of each test build.
7. **Git:** commits in `~/smg-ps3/nebula-ps3` (and `~/smg-ps3/ref/nebula` branch `ps3`). There's no global git identity,
   so set `GIT_AUTHOR_NAME=user GIT_AUTHOR_EMAIL=... GIT_COMMITTER_NAME=user GIT_COMMITTER_EMAIL=...` (copy the email from
   `git log -1 --format=%ae`). Commit only working steps, with a message saying what was found and why.
8. **Don't run `cargo`** (the importer) unless the user asks; ask them to run importer commands themselves.
9. Never leave test-only builds (scripted input, auto-exit) installed for the user.

---

## 1. What this is

A native PS3 (PPU + RSX + SPU, PSL1GHT, HEN) port of **Nebula 2**, a decompilation-based 64-bit PC port of Super Mario
Galaxy (game code from Petari, CC0; Nebula runtime GPL-3.0). We don't use Nebula's PC runtime. We wrote our own **host**
(C) that implements Nebula's `NebulaHostServices` (≈81 services: assets, memory, input, audio, rendering...) on the PS3.

Current state (hardware, 2026-11-15):
- Boots, title screen and File Select **look correct** (the user says rendering is accurate).
- Title screen ~**60 fps**; File Select ~**30 fps at 1080p** (RSX-bound, see §6).
- Audio works (SPU mixer).
- **Warping to the Observatory (AstroGalaxy) hangs** on hardware (works in RPCS3). Top open bug, see §5.
- Memory leak in the renderer is fixed (§7).

---

## 2. Directory map

| Path (WSL) | What |
|---|---|
| `~/smg-ps3/nebula-ps3/` | **Our repo**: host, build scripts, tools. Work here. |
| `~/smg-ps3/nebula-ps3/host/host.c` | Host services, threads (render thread, audio clock), watchdog, memory report, USRDIR switches, debug warp table |
| `host/render_core.c` | Renderer core: registries (textures/models/tables/materials/pipelines, **deduplicated by content**), frame-list walk, CPU vertex shading, particles/glyphs, clipping, `[perf]` lines |
| `host/render_rsx.c` | RSX backend (built with **ppu-gcc**, not clang): surfaces, textures (linear A8R8G8B8, no mips), pixel programs (programs.bin), vertex programs on the RSX (vprograms.bin), mesh copies in RSX memory, frame fence, command-buffer callback wrapper |
| `host/render_soft.c` | Software renderer (used by the Linux/QEMU harness only) |
| `host/render.h` | Backend interface `RBackend`, `RENDER_AT` breadcrumbs (+ 32-step history) |
| `host/audio.c`, `mix_voice.c`, `host/spu/mixer_spu.c` | Audio: per-voice mixer on an SPU, libaudio port, chunk cache loader thread |
| `host/debug.c` | Debug menu (L3+R3): warp, stats overlay, frame-rate modes, resolution row |
| `host/shader_bridge.cpp`, `programs/programs_vs.cpp` | The game's vertex programs translated to C++ (CPU fallback) |
| `programs/programs.bin`, `programs/vprograms.bin` | Pixel / vertex programs compiled for the RSX (**both must be in USRDIR**) |
| `tools/` | HLSL→Cg converters, packers (`pack_programs.py`, `pack_vprograms.py`, `build_programs.sh`) |
| `build_ps3_host.sh` | **Main PS3 build** → `build-ps3/EBOOT.BIN` (+ PKG) |
| `compile_ps3.sh` | Compiles Nebula's game code (1609 files) for PS3 with clang into `build-ps3/obj` (slow, only when game code changes) |
| `harness_be.sh`, `compile_be.sh` | Big-endian PPC64 **QEMU harness** (Linux user-mode), §4 |
| `ps3_pkg.sh` | Make a PKG (APPID SMGP00001) |
| `~/smg-ps3/ref/nebula/` | Nebula clone, branch **`ps3`** (our game-side patches, e.g. lazy archives, arena trace, sound peek). HEAD 11ae371 |
| `~/smg-ps3/content-be/game.pak` | Big-endian cooked game data (4.3 GB). On the PS3 it's in USRDIR |
| `/usr/local/ps3dev` | PS3DEV toolchain (ppu-gcc 7.2, PSL1GHT). PSL1GHT sources: `~/ps3dev/build/PSL1GHT/` |
| `~/smg-ps3/tools/cross` | Cross binutils + qemu-ppc64 for the harness (needs `LD_LIBRARY_PATH=$X/usr/lib/x86_64-linux-gnu`) |

On the PS3: `/dev_hdd0/game/SMGP00001/USRDIR/` holds `EBOOT.BIN`, `game.pak`, `programs.bin`, `vprograms.bin`,
`saves/`, and writes `smg.log`, `smg_steps.txt`.

---

## 3. Build

```sh
cd ~/smg-ps3/nebula-ps3
./build_ps3_host.sh > /tmp/build.log 2>&1; echo rc=$?; grep -i error /tmp/build.log
cp build-ps3/EBOOT.BIN "/mnt/c/Users/<user>/Desktop/Mario galaxy ps3/EBOOT.BIN"
```
- Host C files are compiled with **clang** (`--target=powerpc64-unknown-elf`), except `render_rsx.c`, which uses
  **ppu-gcc** because PSL1GHT's GCM headers use 32-bit pointer fields (`mode(SI)`) that clang can't lay out. Function
  pointers handed to Sony libs use `__get_opd32(fn)` (works only in ppu-gcc-compiled code).
- `-Werror=implicit-function-declaration`: include the right PSL1GHT header (e.g. `sysGetSystemTime` → `<lv2/systime.h>`).
- Game objects only need rebuilding (`compile_ps3.sh`) if you change Nebula game code in `~/smg-ps3/ref/nebula`.
- Test-build knobs (env when building): `SMG_TEST_SECONDS=90` (auto-exit), `SMG_HOST_CFLAGS`, `SMG_RSX_CFLAGS`,
  `SMG_AUDIO_CFLAGS=-DSMG_AUDIO_DUMP=40`, `SMG_GAME_CFLAGS`. Default release build: no auto-exit, no scripted input.

**USRDIR switch files** (empty files the user can create; read at boot in host.c): `no_render_thread`, `no_audio`,
`no_spu`, `res720` (never pick 1080p), `own_ring` (our experimental command ring, broken, don't recommend).

---

## 4. Testing without hardware: the QEMU harness

Linux big-endian PPC64 build of the same game + host with the software renderer. It doesn't model PPU speed or the
RSX, so use it for **correctness** (crashes, leaks, logic), never for performance.

```sh
cd ~/smg-ps3/nebula-ps3
# game objects with the PS3 defines (only when game code changed; ~1 min on 16 cores):
SMG_BE_DEFS="-DNEBULA_PS3=1 -DNEBULA_LAZY_ARCHIVES=1" ./compile_be.sh
./harness_be.sh                      # builds host + links build-be/smg_nebula
X=$HOME/smg-ps3/tools/cross
mkdir -p run/mytest && cp -r run/saves/. run/mytest/saves && cd run/mytest
NEBULA_PAK=$HOME/smg-ps3/content-be/game.pak NEBULA_SAVES=saves SMG_SOFT_SIZE=640x360 SMG_SHOT=600,1200 \
  SMG_WARP=EggStarGalaxy:1 timeout 300 $X/usr/bin/qemu-ppc64 -L $X/usr/powerpc64-linux-gnu \
  $HOME/smg-ps3/nebula-ps3/build-be/smg_nebula > log.txt 2>&1
```
- `SMG_WARP=<stage>:<star>` warps once after frame 600 (stage ids in host.c `kWarpStages`, e.g. `AstroGalaxy`).
- `SMG_SHOT=frames` writes `shot_<frame>.png` (software renderer draws only those frames, so no `[perf]` lines).
- `SMG_INPUT="650:cross,660:,..."` scripts pad presses.
- The harness logs `frame N; heap X KB in use; renderer: ... tables, materials, pipelines (found again, new)` every 600 frames.
- **Not deterministic** run to run (star twinkle timing): don't trust byte-compares of screenshots; compare visually,
  or repeat runs. A pure-python PNG diff exists in the old scratchpad. Rewrite it if needed (no numpy in WSL).
- Symbolize harness crashes: `LD_LIBRARY_PATH=$X/usr/lib/x86_64-linux-gnu $X/usr/bin/powerpc64-linux-gnu-addr2line -f -C -e build-be/smg_nebula 0x<pc - 0x100000000>`.
- Hardware crashes: `ppu-addr2line -e build-ps3/smg_nebula.elf <addr>`.

---

## 5. OPEN BUG #1: hang when warping to the Observatory (hardware only)

**Symptom:** warp (debug menu L3+R3 → warp) to AstroGalaxy. The stage loads, then the picture freezes. After 15 s the
watchdog writes a report to `smg.log` and returns to the XMB. RPCS3 never hangs here. Before 2026-11-15 the user
reported "any warp crashes" on the PS3. Good Egg was never tested on hardware.

**What the watchdog showed (twice, two builds):**
```
watchdog: game thread waiting for the render lock (15 s); render thread drawing for 15 s; render lock held by the render thread
watchdog: render steps N, the last ones: ... [core: item (index, flags) 198 8] [rsx: draw (first vertex, count) 6137 126]
watchdog: GPU put 0x00077fd8 get 0x00077fd8 ... (render steps not moving: stuck in one step)
```
So the **render thread is stuck** right after issuing a CPU-path draw (item 198, a 126-vertex draw), and the **RSX is
idle** (put == get, it has consumed everything). put/get 0x77fd8 sits just below a 32 KB boundary of the 512 KB
system command buffer.

**What I tried, and what we learned:**
- Hypothesis "Sony's command-buffer callback deadlocks": commit af0f07d replaced it with our own ring and callback
  (`ring_callback` in render_rsx.c). **That broke everything:** the RSX stalled at frame 59 in the menu. Reverted
  in 2586370 (now only behind `USRDIR/own_ring`). Don't revive it without a new idea.
- RPCS3's `cellGcmCallback` (Sony's protocol: 32 KB segments, `put = current`, jump written but not flushed, wait
  until `get` leaves the new segment) suggests the system callback **can't** hang with get == put. So the hang may not
  be in the callback at all.
- **Current build (2586370) has the diagnostics to settle it:** the system callback is wrapped (`sys_callback_wrap`)
  with breadcrumbs `rsx: system command buffer callback` / `rsx: system callback returned`, and every RSX draw ends
  with `rsx: draw issued`. **Next step: get the user's smg.log from an Observatory warp with this build** and read
  the last 32 steps:
  - last step = `system command buffer callback` → stuck inside Sony's callback (then find out why: e.g. a mid-command
    count larger than a 32 KB segment? `rsxLoadVertexProgramParameterBlock` can emit up to ~7.5 KB at once).
  - last step = `draw issued` (no next `core: item`) → stuck in render_core between items (realloc in `grow_verts`?
    newlib lock? `getenv` calls in the draw loop: `SMG_UVLOG`, `SMG_PROGRAMS`, `SMG_TEXLOG`, `SMG_STATS` are called
    per draw/chunk, take newlib's env lock and are worth caching once anyway).
  - last step = `draw (first vertex, count)` with no `draw issued` → inside the `rsxDraw*` call itself.
- Other hardware-only suspects: thread interplay (game thread's `heap_realloc` was the last host call each time;
  newlib malloc/env locks under two PPU threads), uninitialized memory (RPCS3 zero-fills differently), stack size of
  the render thread (256 KB) or the watchdog (64 KB).
- Workaround to test the thread theory: `USRDIR/no_render_thread` (one thread does game + render).

---

## 6. OPEN #2: performance (target: steady 60 fps)

How to read the hardware `smg.log` (every 600 frames):
```
[perf] frame N: F fps, game X ms, render Y ms (shade a, assemble b, rsx c); ...
[perf] frame N shading: glyphs .. ms, particles .. ms, ring .., CPU meshes .., RSX meshes ..
[rsx] waits for the RSX: n frames, Z ms a frame on average   <- PPU waiting for the GPU (frame F-2 fence)
[host] game thread: T ms waiting for the render lock in 600 frames
```
History of what was fixed (all on hardware):
1. `vprograms.bin` was missing from USRDIR → everything vertex-shaded on the CPU (12 fps). **Both programs.bin and
   vprograms.bin must be installed.**
2. Render thread waited for each flip before encoding → PPU and RSX took turns → locked 30 fps. Now a **frame fence**:
   backend label 200 (`FRAME_LABEL`) written per frame; the PPU waits only for frame F-2 (`wait_frame_done`), and
   `gcmSetWaitFlip` keeps the RSX off the visible buffer. Title went to ~60 fps.
3. Particles were 5-18 ms of the PPU: now expanded 64 at a time in cache, per-particle matrix/colours once
   (`particle_corners`, `particle_chunk` in render_core.c), byte→float by table. ~5.8 ms for 17k vertices, still the
   biggest PPU cost in menus.

**Where it stands:** in File Select at 1080p, `waits for the RSX` ≈ 16 ms/frame → **RSX-bound**. Likely causes:
- All textures are **linear, unswizzled, no mipmaps** (`upload()` in render_rsx.c: `pot = 0`, `mipmap = 1`). Linear
  textures and no mips are slow for the RSX texture cache. An earlier swizzled upload "scrambled" textures (see the
  `swizzle_at` helper). Fixing swizzle and adding mips (generate on CPU at upload) is the main RSX win.
- 1080p fill rate. Ask the user to compare with `res720` (they haven't yet).
- Per draw, every texture unit is re-bound and full vertex-program constant blocks are re-uploaded (command volume).

PPU side, next ideas: move particle expansion to an SPU or into a vertex program; skip `memset` of the 228-byte
`RVertex`; shrink the 44-float RSX ring vertex (`VERTEX_FLOATS`) for particles; cache `getenv` results.

**PPU note:** the PPU is in-order with 2 SMT threads sharing one core (game thread + render thread). Load-hit-store
stalls (store then reload, int↔float conversion through memory) and L2 misses (512 KB) dominate; avoid big
intermediate arrays.

---

## 7. Memory (214 MB usable)

`[host] memory:` lines report free memory, heap, arenas, "private copies" (whole archives the game read into RAM),
textures, registries. File Select ≈ 86-100 MB free; Observatory ≈ 39-44 MB free; Good Egg in RPCS3 ≈ 29 MB free.
- **Fixed leak (eef7da0):** texture tables / materials / pipelines were appended on every registration (the game
  re-registers every frame) → heap grew until a crash. Now hashed and deduplicated like Nebula's `registries.cpp`, and
  looked up **without** the render lock (index is game-thread-only).
- Biggest consumer: **private copies** (`svc_asset_map_private`, GameAssets.cpp `loadMapped`): each planet archive
  (1-4 MB) is read whole (Good Egg ≈ 81 MB total). Folders ≥ 8 MB are lazy (1 MB pages).
- RSX local memory (256 MB) holds textures and the mesh copies (Observatory ~10 MB, Good Egg ~100 MB uploaded).

---

## 8. Architecture notes you'll need

- **Threads (PPU):** game thread (main; Nebula game step + registrations), `smg-render` (draws the frame list taken
  from a one-slot mailbox, holds `gRenderLock` while drawing), audio output thread (libaudio port, also the game's
  sound clock), `smg-sound-load` (chunk cache), `smg-watchdog` (15 s no-frame → report → XMB). SPU: audio mixer.
- Registrations from the game thread take `gRenderLock` (wrappers `LOCKED_U32` in host.c), except table/material/
  pipeline lookups that hit the dedup index (`FOUND_OR_LOCKED`).
- **Breadcrumbs:** `RENDER_AT(what, a, b)` (render.h) records the renderer's position plus a 32-step history; the
  watchdog prints them. `SVC_AT` records the last host service. Add breadcrumbs before guessing.
- **Vertex paths:** rigid meshes run the game's vertex program on the RSX (`d->gpu`, mesh copied once into RSX memory
  by `mesh_copy`); skinned meshes, ring (2D/UI), glyphs and particles are shaded on the CPU into `RVertex` and written
  to the per-frame vertex ring `gVerts[gFrames & 1]` (MAX_VERTICES 128K per frame).
- **Pixel programs:** the game's generated pixel shaders as RSX fragment programs (`programs.bin`, looked up by
  64-bit id); written shaders (font, particle) embedded (`host/shaders/*.fcg`, compiled by cgcomp in the build).
- Per-frame rings (vertices, indices, fragment programs) are double-buffered by frame parity; frees are delayed 2 frames.
- Big-endian gotchas: `.ast` stream samples are little-endian in the BE pak (the loader byteswaps); `.aw` are BE.
- PSL1GHT gotchas: `rsxSetVertexProgramConstants` is buggy (use `rsxLoadVertexProgramParameterBlock`); cgcomp's
  relative addressing doesn't work (skinned meshes stay on CPU); use lv2 `sysLv2Fs*` syscalls, not `sysFs*`.

---

## 9. Commit history of 2026-11-15 (newest first)

- `2586370` System command buffer again; callback wrapped for breadcrumbs; `draw issued` breadcrumb.
- `af0f07d` (BAD, reverted) own command ring; particle colour LUT + clip in registers (that part is fine).
- `8d1fe12` Particles chunked; render breadcrumb history in the watchdog.
- `98cb09c` Frame fence (label 200) instead of waiting for every flip; per-kind shading in `[perf]`.
- `eef7da0` Registry dedup (leak fix); `harness_be.sh`; `compile_be.sh` takes `SMG_BE_DEFS`.

## 10. Suggested next steps, in order

1. Get the Observatory-warp `smg.log` from build 2586370; locate the hang from the last 32 render steps (§5); fix it.
2. Have the user compare File Select at 1080p vs `res720` (RSX-bound check).
3. RSX texture work: correct swizzled uploads + mipmaps (§6). Verify visually with the user (ask for a photo/screenshot).
4. PPU: particles cheaper still (SPU or vertex program), cache `getenv`.
5. Memory: reduce private archive copies before larger galaxies (Good Egg needs ~65 MB more than File Select).
