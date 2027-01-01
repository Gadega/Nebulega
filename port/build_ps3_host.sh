#!/bin/sh
# Compile the PS3 host, link it with the game objects (compile_ps3.sh) and make the PKG. Stops at the first failure,
# so a stale package is never produced.
set -e
cd "$(dirname "$0")"
P=${PS3DEV:-/usr/local/ps3dev}; export PATH=$P/bin:$P/ppu/bin:$PATH
command -v clang >/dev/null || export PATH=$HOME/smg-ps3/tools/llvm/LLVM-21.1.8-Linux-X64/bin:$PATH
# cgcomp loads NVIDIA's libCg.so: this machine's unpacked copy when it is not installed (apt-get download libcg; dpkg-deb -x)
[ -d $HOME/smg-ps3/tools/cg/usr/lib/x86_64-linux-gnu ] && export LD_LIBRARY_PATH=$HOME/smg-ps3/tools/cg/usr/lib/x86_64-linux-gnu:$LD_LIBRARY_PATH
HERE=$(cd "$(dirname "$0")" && pwd)
# Nebula's tree: the release's ../nebula, else this machine's checkout (NEBULA_DIR overrides).
if [ -n "$NEBULA_DIR" ]; then N=$NEBULA_DIR; elif [ -d "$HERE/../nebula/native" ]; then N=$(cd "$HERE/../nebula" && pwd); else N=$HOME/smg-ps3/ref/nebula; fi
# The vertex programs with a projected texgen (tools/projective_vps.py): render_rsx.c can transform them on the CPU.
[ -d programs/vcg ] && python3 tools/projective_vps.py programs/vcg ${NEBULA_PROGRAMS:-$N/runtime/src/render/programs}/table.tsv host/projective_vps.h # else the shipped header
# The Decomp Room's tables (tools/decomp_room.py) from the big-endian store, when this machine has it; else the shipped header.
STORE=${SMG_STORE:-$HOME/smg-ps3/content-be/game.pak}
[ -f "$STORE" ] && python3 tools/decomp_room.py "$STORE" >/dev/null
S=$P/ppu/powerpc64-ps3-elf; G=$P/ppu/lib/gcc/powerpc64-ps3-elf/7.2.0
rm -f build-ps3/host.o build-ps3/smg_nebula.elf build-ps3/smg_nebula.pkg
# Shaders: Cg -> RSX microcode (cgcomp), embedded as C arrays. Our cgcomp (tools/cgcomp-fixed): PSL1GHT's let cgc's
# temporary R0 share the colour output's register, so a value kept in R0.x past the colour's write was lost (the Sun's
# glare took its alpha from the rainbow's red). Temps now start at R1/H2.
# the fixed cgcomp: tools/cgcomp (build it once with make), else this machine's copy
if [ -x "$HERE/tools/cgcomp/cgcomp" ]; then export PATH=$HERE/tools/cgcomp:$PATH; else export PATH=$HOME/smg-ps3/tools/cgcomp-fixed:$PATH; fi
(cd host/shaders && python3 generate_particle_fast.py && python3 generate_particle_cases.py && python3 generate_particle_slim.py && python3 generate_particle_band.py && python3 generate_material_fixes.py && cgcomp -v full.vcg full.vpo >/dev/null && cgcomp -f basic.fcg basic.fpo >/dev/null && cgcomp -f font.fcg font.fpo >/dev/null && cgcomp -f particle.fcg particle.fpo >/dev/null && cgcomp -v gputest.vcg gputest.vpo >/dev/null && cgcomp -v flat.vcg flat.vpo >/dev/null && cgcomp -v particle_rsx.vcg particle_rsx.vpo >/dev/null && cgcomp -v particle_ring.vcg particle_ring.vpo >/dev/null && for f in bloom_down bloom_box bloom_gauss4 bloom_gauss8 bloom_gauss12 bloom_gauss16 bloom_add bloom_add1; do cgcomp -f $f.fcg $f.fpo >/dev/null || exit 1; done && python3 - <<'PY'
import pathlib, sys
sys.path.insert(0, '../../tools')
from pack_vprograms import strip
out=['/* Generated from full.vcg, basic.fcg and font.fcg by cgcomp (build_ps3_host.sh). */','#include <stdint.h>']
for f,name in (('full.vpo','smg_full_vpo'),('basic.fpo','smg_basic_fpo'),('font.fpo','smg_font_fpo'),('particle.fpo','smg_particle_fpo'),('gputest.vpo','smg_gputest_vpo'),('flat.vpo','smg_flat_vpo'),('particle_rsx.vpo','smg_particle_rsx_vpo'),('particle_ring.vpo','smg_particle_ring_vpo'),('bloom_down.fpo','smg_bloom_down_fpo'),('bloom_box.fpo','smg_bloom_box_fpo'),('bloom_gauss4.fpo','smg_bloom_gauss4_fpo'),('bloom_gauss8.fpo','smg_bloom_gauss8_fpo'),('bloom_gauss12.fpo','smg_bloom_gauss12_fpo'),('bloom_gauss16.fpo','smg_bloom_gauss16_fpo'),('bloom_add1.fpo','smg_bloom_add1_fpo'),('bloom_add.fpo','smg_bloom_add_fpo')):
    b=pathlib.Path(f).read_bytes()
    if f in ('flat.vpo', 'particle_rsx.vpo', 'particle_ring.vpo'): b = strip(b) # rc row metadata, as the existing packed vertex programs
    out.append('const uint8_t %s[%d] __attribute__((aligned(64))) = {%s};'%(name,len(b),','.join(str(x) for x in b)))
pathlib.Path('basic_shaders.h').write_text('\n'.join(out)+'\n')
PY
)
# PSL1GHT's headers first (-I, as its makefiles do): its sys/file.h holds the lv2 syscalls newlib's would hide.
CFLAGS="--target=powerpc64-unknown-elf -mcpu=ppc64 -mlong-double-64 -fno-pic -O2 -gline-tables-only -gdwarf-4 -fno-use-init-array \
    -std=gnu11 -nostdinc -I$P/ppu/include -isystem include-ps3 -isystem $G/include -isystem $G/include-fixed -isystem $S/include \
    -D__PPU__ -DSMG_TEST_SECONDS=${SMG_TEST_SECONDS:-0} ${SMG_HOST_CFLAGS} -Wall -Wno-unused-parameter -Wno-unused-function \
    -Werror=implicit-function-declaration -I$N/native/include"
# Audit hybrid eligibility whenever the generated CPU shader source changes.
python3 tools/generate_hybrid_shaders.py
for f in host render_core debug; do
    clang $CFLAGS -c host/$f.c -o build-ps3/$f.o
done
# The game's vertex programs (tools/hlsl_to_cpp.py --vertex) and their C entry points; pixel programs run as Cg.
CXXFLAGS="--target=powerpc64-unknown-elf -mcpu=ppc64 -mlong-double-64 -fno-pic -O2 -g0 -fno-use-init-array \
    -std=gnu++17 -fno-exceptions -fno-rtti -nostdinc -nostdinc++ -isystem $S/include/c++/7.2.0 \
    -isystem $S/include/c++/7.2.0/powerpc64-ps3-elf -isystem include-ps3 -isystem $G/include -isystem $G/include-fixed \
    -isystem $S/include -D__PPU__ -DSH_NO_PIXEL -w -Ihost -I$N/native/include"
if [ ! -f build-ps3/programs_vs.o ] || [ programs/programs_vs.cpp -nt build-ps3/programs_vs.o ] || [ host/shader_rt.h -nt build-ps3/programs_vs.o ]; then
    clang++ $CXXFLAGS -c programs/programs_vs.cpp -o build-ps3/programs_vs.o
fi
clang++ $CXXFLAGS -c host/shader_bridge.cpp -o build-ps3/shader_bridge.o
# Nebula's written materials (tools/written_materials.py): vertex stages as C++ for the CPU, pixel stages as Cg for the
# RSX, embedded with their shader numbers, coordinates and whether they read the second colour.
python3 -I tools/written_materials.py $N/runtime/src/render/materials host >/dev/null
# Hand-written stages for materials the translator skips (host/shaders/written_hand): copied over, their list.tsv rows
# marked as having both stages.
for f in host/shaders/written_hand/*.fcg host/shaders/written_hand/*.vcg; do [ -f "$f" ] && cp "$f" host/shaders/written/; done
for f in host/shaders/written_hand/*.vcg; do
    [ -f "$f" ] || continue
    n=$(basename "$f" .vcg)
    awk -v n="$n" 'BEGIN{FS=OFS="\t"} $1==n{$6=1;$7=1} {print}' host/shaders/written/list.tsv > host/shaders/written/list.tsv.new &&
        mv host/shaders/written/list.tsv.new host/shaders/written/list.tsv
done
clang++ $CXXFLAGS -c host/written_vs.cpp -o build-ps3/written_vs.o
# The full-screen effect materials' pixel stages, one program per case (tools/fx_variants.py -> host/fx_shaders.h).
python3 -I tools/fx_variants.py host >/dev/null
(cd host/shaders/written && rm -f *.vpo && for f in *.fcg; do cgcomp -f $f ${f%.fcg}.fpo >/dev/null 2>&1 || rm -f ${f%.fcg}.fpo; done && for f in *.vcg; do cgcomp -v $f ${f%.vcg}.vpo >/dev/null 2>&1 || rm -f ${f%.vcg}.vpo; done && python3 - <<'PY2'
import pathlib
out=['/* Written materials\' pixel stages for the RSX (build_ps3_host.sh from tools/written_materials.py). */','#include <stdint.h>']
table=[]
vtable=[]
for line in pathlib.Path('list.tsv').read_text().split('\n'):
    if not line.strip(): continue
    name,shader,rows,coords,color1,vertex,vp=line.split('\t')
    fv=pathlib.Path(name+'.vpo')
    if vp=='1' and fv.exists() and pathlib.Path(name+'.fpo').exists():
        import sys; sys.path.insert(0, '../../../tools'); import pack_vprograms
        bv=pack_vprograms.strip(fv.read_bytes())  # each rc[] row's number in values[0], as upload_vertex_constants reads it
        out.append('static const unsigned char smg_written_vp_%s[%d] __attribute__((aligned(64)))={%s};'%(name,len(bv),','.join(map(str,bv))))
        body=pathlib.Path(name+'.vcg').read_text().split('void main(')[0]  # material_vertex: does it read the vertex colours?
        colour=1 if ('v.color0' in body or 'v.color1' in body) else 0
        vtable.append('    {%s, %s, %d, smg_written_vp_%s, sizeof(smg_written_vp_%s)},'%(shader,rows,colour,name,name))
    f=pathlib.Path(name+'.fpo')
    if vertex!='1' or not f.exists(): continue
    b=f.read_bytes()
    out.append('static const unsigned char smg_written_%s[%d] __attribute__((aligned(64)))={%s};'%(name,len(b),','.join(map(str,b))))
    table.append('    {%s, %s, %s, smg_written_%s, sizeof(smg_written_%s)},'%(shader,coords,color1,name,name))
    ff=pathlib.Path(name+'_fast.fpo')  # a hand-tuned variant (written_hand/<name>_fast.fcg): shader | 0x80, taken under opt writtenfast
    if ff.exists():
        b=ff.read_bytes()
        out.append('static const unsigned char smg_written_%s_fast[%d] __attribute__((aligned(64)))={%s};'%(name,len(b),','.join(map(str,b))))
        table.insert(0,'    {%d, %s, %s, smg_written_%s_fast, sizeof(smg_written_%s_fast)},'%(int(shader)|0x80,coords,color1,name,name))
    for suffix in ('_fast2', '_fast3'):  # more hand-tuned variants, each before the others in the table (render_rsx.c chooses)
        ff2=pathlib.Path(name+suffix+'.fpo')
        if ff2.exists():
            b=ff2.read_bytes()
            out.append('static const unsigned char smg_written_%s%s[%d] __attribute__((aligned(64)))={%s};'%(name,suffix,len(b),','.join(map(str,b))))
            table.insert(0,'    {%d, %s, %s, smg_written_%s%s, sizeof(smg_written_%s%s)},'%(int(shader)|0x80,coords,color1,name,suffix,name,suffix))
out.append('typedef struct WrittenFp { uint8_t shader, coords, color1; const unsigned char* blob; uint32_t size; } WrittenFp;')
out.append('static const WrittenFp kWrittenFp[] = {\n%s\n};'%'\n'.join(table))
out.append('/* Their vertex stages as RSX vertex programs (rc[24...] the material rows). */')
out.append('typedef struct WrittenVp { uint8_t shader, rows, colour; const unsigned char* blob; uint32_t size; } WrittenVp;')
out.append('static const WrittenVp kWrittenVp[] = {\n%s\n};'%'\n'.join(vtable or ['    {0, 0, 0, 0, 0},']))
pathlib.Path('../written_shaders.h').write_text('\n'.join(out)+'\n')
PY2
)
# The RSX backend with PSL1GHT's own compiler: its GPU headers use GCC's 32-bit pointer fields (mode(SI)),
# which clang cannot lay out.
mkdir -p build-ps3/spu
# The kept draws' encoder (host/spu/enc_spu.c) with PSL1GHT's librsx command functions compiled for the SPU.
$P/spu/bin/spu-gcc -O2 -std=gnu11 -Wall -Wno-unused-function -fno-strict-aliasing -ffunction-sections -fdata-sections -Wl,--gc-sections -I$P/spu/include -Ihost -Ihost/spu -Ihost/spu/librsx/shim -idirafter $P/ppu/include host/spu/enc_spu.c -o build-ps3/spu/enc_spu.elf -L$P/spu/lib -lsputhread -lm
$P/spu/bin/spu-strip build-ps3/spu/enc_spu.elf -o build-ps3/spu/enc_spu_stripped.elf
python3 - <<'PY'
import pathlib
b=pathlib.Path('build-ps3/spu/enc_spu_stripped.elf').read_bytes()
pathlib.Path('host/spu/enc_spu_bin.h').write_text('/* Generated by build_ps3_host.sh from host/spu/enc_spu.c. */\nstatic const unsigned char smg_enc_spu[%d] __attribute__((aligned(128))) = {%s};\n'%(len(b),','.join(str(x) for x in b)))
PY
ppu-gcc -O2 -g -std=gnu11 -mhard-float -maltivec -Wall -Wno-unused-parameter -Werror=implicit-function-declaration -I$P/ppu/include \
    -I$N/native/include -Ihost -DSMG_TEST_SECONDS=${SMG_TEST_SECONDS:-0} ${SMG_RSX_CFLAGS} -c host/render_rsx.c -o build-ps3/render_rsx.o
ppu-gcc -O2 -g -std=gnu11 -mhard-float -Wall -Werror=implicit-function-declaration -I$P/ppu/include \
    -c host/ps3_sys.c -o build-ps3/ps3_sys.o
# The XMB pictures from the player's store (tpl_png.c, xmb_setup.c) and the PS3 saved data (ps3_savedata.c).
# NEBULEGA_VERSION=1.0 ./build_ps3_host.sh: a released build shows its version on the setup screen (none otherwise).
VERSION_DEF=""
[ -n "$NEBULEGA_VERSION" ] && VERSION_DEF="-DNEBULEGA_VERSION=\"$NEBULEGA_VERSION\""
# The setup screen's picture and fonts (assets/setup: Webb "Cosmic Cliffs", public domain; Orbitron, SIL OFL 1.1) go into
# the EBOOT; setup_ui.c draws them (FreeType from the PS3 toolchain's portlibs, stb_image for the JPEG).
python3 tools/embed_setup_assets.py assets/setup host/setup_assets.h
ppu-gcc -O2 -g -std=gnu11 -mhard-float -Wall -Wno-unused-function -Werror=implicit-function-declaration -I$P/ppu/include -I$P/portlibs/ppu/include \
    -I$P/portlibs/ppu/include/freetype2 -I$N/third_party/stb -I$N/native/include -Ihost -D__PPU__ -c host/setup_ui.c -o build-ps3/setup_ui.o
# The game's movies (movie.c): libjpeg (portlibs) decodes the pictures on a thread of their own; AltiVec writes the planes.
# libjpeg is our own -O3 build (tools/libjpeg-ppu: the portlibs one is built with no -O at all, 40.9 ms a 640x368 picture
# on hardware); its headers and library come first.
# Build it with: CFLAGS="-O3 -mcpu=cell" ./configure --host=powerpc64-ps3-elf && make (jpeg-8b); without it the portlibs one links.
JPEG=${SMG_LIBJPEG:-$HOME/smg-ps3/tools/libjpeg-ppu}
ppu-gcc -O2 -g -std=gnu11 -mhard-float -maltivec -Wall -Werror=implicit-function-declaration -I$P/ppu/include -I$JPEG/src/jpeg-8b -I$P/portlibs/ppu/include -Ihost -D__PPU__ \
    -c host/movie.c -o build-ps3/movie.o
for f in tpl_png xmb_setup ps3_savedata setup_screen; do
    ppu-gcc -O2 -g -std=gnu11 -mhard-float -Wall -Werror=implicit-function-declaration -I$P/ppu/include -I$P/portlibs/ppu/include -Ihost -D__PPU__ $VERSION_DEF \
        -c host/$f.c -o build-ps3/$f.o
done
ppu-gcc -O2 -g -std=gnu11 -mhard-float -Wall -Werror=implicit-function-declaration -I$P/ppu/include -Ihost -D__PPU__ \
    -c host/ps3_move.c -o build-ps3/ps3_move.o
# The PS3 Lab link (host/lab.c, ps3lab.h): on only when the lab's runner started the game.
ppu-gcc -O2 -g -std=gnu11 -mhard-float -Wall -Wno-unused-function -I$P/ppu/include -Ihost -D__PPU__ \
    -c host/lab.c -o build-ps3/lab.o
# Play sessions (host/session.c): a player's run through every galaxy recorded, and replayed.
ppu-gcc -O2 -g -std=gnu11 -mhard-float -Wall -Werror=implicit-function-declaration -I$P/ppu/include -I$N/native/include -Ihost -D__PPU__ \
    -c host/session.c -o build-ps3/session.o
# Sound: the voice mixer's SPU program (embedded as an array), then the PPU side (audio.c) with the same renderer for when
# no SPU runs it.
mkdir -p build-ps3/spu
$P/spu/bin/spu-gcc -O3 -std=gnu11 -Wall -ffunction-sections -fdata-sections -Wl,--gc-sections -I$P/spu/include -Ihost \
    host/spu/mixer_spu.c host/mix_voice.c -o build-ps3/spu/mixer_spu.elf -L$P/spu/lib -lsputhread -lm
$P/spu/bin/spu-strip build-ps3/spu/mixer_spu.elf -o build-ps3/spu/mixer_spu_stripped.elf
python3 - <<'PY'
import pathlib
b = pathlib.Path('build-ps3/spu/mixer_spu_stripped.elf').read_bytes()
pathlib.Path('host/spu/mixer_spu_bin.h').write_text('/* Generated by build_ps3_host.sh from host/spu/mixer_spu.c. */\n#include <stdint.h>\n'
    'static const uint8_t smg_mixer_spu[%d] __attribute__((aligned(128))) = {%s};\n' % (len(b), ','.join(str(x) for x in b)))
PY
$P/spu/bin/spu-gcc -O3 -std=gnu11 -Wall -ffp-contract=off -I$P/spu/include -Ihost host/spu/worker_spu.c -o build-ps3/spu/worker_spu.elf -L$P/spu/lib -lsputhread
$P/spu/bin/spu-strip build-ps3/spu/worker_spu.elf -o build-ps3/spu/worker_spu_stripped.elf
python3 - <<'PY'
import pathlib
b=pathlib.Path('build-ps3/spu/worker_spu_stripped.elf').read_bytes()
pathlib.Path('host/spu/worker_spu_bin.h').write_text('static const unsigned char smg_worker_spu[%d] __attribute__((aligned(128))) = {%s};\n'%(len(b),','.join(str(x) for x in b)))
PY
# The skinning SPU (skin_async.c): skinned meshes placed straight into the RSX's vertex ring.
$P/spu/bin/spu-gcc -O3 -std=gnu11 -Wall -ffp-contract=off -I$P/spu/include -Ihost host/spu/skin_spu.c -o build-ps3/spu/skin_spu.elf -L$P/spu/lib -lsputhread
$P/spu/bin/spu-strip build-ps3/spu/skin_spu.elf -o build-ps3/spu/skin_spu_stripped.elf
python3 - <<'PY'
import pathlib
b=pathlib.Path('build-ps3/spu/skin_spu_stripped.elf').read_bytes()
pathlib.Path('host/spu/skin_spu_bin.h').write_text('/* Generated by build_ps3_host.sh from host/spu/skin_spu.c. */\nstatic const unsigned char smg_skin_spu[%d] __attribute__((aligned(128))) = {%s};\n'%(len(b),','.join(str(x) for x in b)))
PY
# The shadow rays' SPUs (ray_async.c): the collision grid walk in double precision rounded to single, as the PPU computes it.
$P/spu/bin/spu-gcc -O2 -std=gnu11 -Wall -ffp-contract=off -I$P/spu/include -Ihost -I$N/native/include host/spu/ray_spu.c -o build-ps3/spu/ray_spu.elf -L$P/spu/lib -lsputhread
$P/spu/bin/spu-strip build-ps3/spu/ray_spu.elf -o build-ps3/spu/ray_spu_stripped.elf
python3 - <<'PY'
import pathlib
b=pathlib.Path('build-ps3/spu/ray_spu_stripped.elf').read_bytes()
pathlib.Path('host/spu/ray_spu_bin.h').write_text('/* Generated by build_ps3_host.sh from host/spu/ray_spu.c. */\nstatic const unsigned char smg_ray_spu[%d] __attribute__((aligned(128))) = {%s};\n'%(len(b),','.join(str(x) for x in b)))
PY
# Clips sampled ahead of time (host/spu/pose_spu.c): the worker pool's pose arithmetic (animation_job.h), same flags.
$P/spu/bin/spu-gcc -O3 -std=gnu11 -Wall -ffp-contract=off -I$P/spu/include -Ihost -I$N/native/include host/spu/pose_spu.c -o build-ps3/spu/pose_spu.elf -L$P/spu/lib -lsputhread
$P/spu/bin/spu-strip build-ps3/spu/pose_spu.elf -o build-ps3/spu/pose_spu_stripped.elf
python3 - <<'PY'
import pathlib
b=pathlib.Path('build-ps3/spu/pose_spu_stripped.elf').read_bytes()
pathlib.Path('host/spu/pose_spu_bin.h').write_text('/* Generated by build_ps3_host.sh from host/spu/pose_spu.c. */\nstatic const unsigned char smg_pose_spu[%d] __attribute__((aligned(128))) = {%s};\n'%(len(b),','.join(str(x) for x in b)))
PY
for f in audio mix_voice spu_jobs skin_async ray_async pose_async vram; do
    ppu-gcc -O2 -g -std=gnu11 -mhard-float -Wall -Wno-unused-parameter -Werror=implicit-function-declaration -I$P/ppu/include \
        -I$N/native/include -Ihost -DSMG_TEST_SECONDS=${SMG_TEST_SECONDS:-0} ${SMG_AUDIO_CFLAGS} -c host/$f.c -o build-ps3/$f.o
done
# SMG_HEAP_CENSUS=1: host/heap_census.c linked in, malloc and its kin wrapped (a diagnostic build)
if [ "${SMG_HEAP_CENSUS:-0}" = 1 ]; then
    ppu-gcc -O2 -g -std=gnu11 -mhard-float -Wall -I$P/ppu/include -c host/heap_census.c -o build-ps3/heap_census.o
    SMG_EXTRA_OBJ="build-ps3/heap_census.o"
    SMG_LDFLAGS="-Wl,--wrap=malloc,--wrap=free,--wrap=realloc,--wrap=calloc,--wrap=memalign"
fi
ppu-g++ -mhard-float -fmodulo-sched -Wl,--gc-sections -Wl,--allow-multiple-definition -o build-ps3/smg_nebula.elf \
    ${SMG_GAME_OBJ:-build-ps3-cpu/obj}/*.o build-ps3/host.o build-ps3/render_core.o build-ps3/debug.o build-ps3/render_rsx.o build-ps3/shader_bridge.o build-ps3/written_vs.o build-ps3/ps3_sys.o build-ps3/ps3_move.o build-ps3/lab.o build-ps3/session.o build-ps3/tpl_png.o build-ps3/xmb_setup.o build-ps3/ps3_savedata.o build-ps3/setup_screen.o build-ps3/setup_ui.o build-ps3/movie.o build-ps3/audio.o build-ps3/mix_voice.o build-ps3/spu_jobs.o build-ps3/skin_async.o build-ps3/ray_async.o build-ps3/pose_async.o build-ps3/vram.o \
    build-ps3/programs_vs.o ${SMG_EXTRA_OBJ} ${SMG_LDFLAGS} \
    -L$P/ppu/lib -L$JPEG -L$P/portlibs/ppu/lib -lfreetype -ljpeg -lz -lrsx -lgcm_sys -lgem -lcamera -lspurs -lsysmodule -lnet -lio -laudio -lsysutil -llv2 -lrt -lm 2>&1 | grep -v "warning" || true
test -f build-ps3/smg_nebula.elf
sh ps3_pkg.sh build-ps3/smg_nebula.elf build-ps3/smg_nebula.pkg SMGP00001 "Super Mario Galaxy (PS3 port test)"
# EBOOT.BIN on its own: copied over USRDIR/EBOOT.BIN of the installed game, no reinstall.
ppu-strip build-ps3/smg_nebula.elf -o build-ps3/eboot.elf
sprxlinker build-ps3/eboot.elf
make_self_npdrm build-ps3/eboot.elf build-ps3/EBOOT.BIN UP0001-SMGP00001_00-0000000000000000 >/dev/null
ls -l build-ps3/EBOOT.BIN
