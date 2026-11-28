#!/bin/sh
# The game's material programs (Nebula's runtime/src/render/programs) for this port:
#   programs/cg/*.fcg + programs.bin   pixel programs as Cg, compiled by cgcomp for the RSX, packed with their layouts
#   programs/vcg/*.vcg + vprograms.bin vertex programs as Cg for the RSX, packed with the varyings they write
#   programs/programs_vs.cpp           vertex programs as C++ (the CPU runs them on every target)
#   programs/programs_ps.cpp           pixel programs as C++ (the software backend)
set -e
cd "$(dirname "$0")/.."
SRC=${1:-$HOME/smg-ps3/ref/nebula/runtime/src/render/programs}
export PATH=${PS3DEV:-/usr/local/ps3dev}/bin:$PATH
export PATH=$HOME/smg-ps3/tools/cgcomp-fixed:$PATH  # temps kept off the colour output register (build_ps3_host.sh)
rm -rf programs/cg
python3 -I tools/hlsl_to_cg.py "$SRC" programs/cg
(cd programs/cg && ls *.fcg | xargs -P"$(nproc)" -I{} sh -c 'n=$(basename {} .fcg); cgcomp -f {} $n.fpo > $n.log 2>&1 || echo "FAIL $n"') | tee programs/fail.txt
test ! -s programs/fail.txt
python3 -I tools/pack_programs.py programs/cg programs/programs.bin "$SRC/table.tsv"
# Vertex programs as Cg for the RSX (the GPU path; the CPU keeps the C++ ones for whatever it draws itself).
rm -rf programs/vcg
python3 -I tools/hlsl_to_cg_vertex.py "$SRC" programs/vcg
(cd programs/vcg && ls *.vcg | xargs -P"$(nproc)" -I{} sh -c 'n=$(basename {} .vcg); cgcomp -v {} $n.vpo > $n.log 2>&1 || echo "FAIL $n"') | tee programs/vfail.txt
python3 -I tools/pack_vprograms.py programs/vcg programs/vprograms.bin "$SRC/table.tsv"
python3 -I tools/hlsl_to_cpp.py "$SRC" programs/programs_vs.cpp --vertex
python3 -I tools/hlsl_to_cpp.py "$SRC" programs/programs_ps.cpp --pixel
