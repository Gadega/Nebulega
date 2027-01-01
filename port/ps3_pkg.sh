#!/bin/sh
# Package an ELF as an installable PKG (PSL1GHT tools). The game's data (game.pak) is not included: it is the user's,
# copied separately to /dev_hdd0/game/$APPID/USRDIR/.
# Usage: ps3_pkg.sh <elf> <out.pkg> <APPID> "<title>"
set -e
P=${PS3DEV:-/usr/local/ps3dev}; export PATH=$P/bin:$P/ppu/bin:$PATH
ELF=$1; OUT=$2; ID=$3; TITLE=$4
CID=UP0001-${ID}_00-0000000000000000
W=$(mktemp -d)
ppu-strip "$ELF" -o $W/app.elf
sprxlinker $W/app.elf
mkdir -p $W/pkg/USRDIR
# "SMG PS3 PORT" until the first start makes the logo from the player's files (host/xmb_setup.c)
cp "$(dirname "$0")/tools/default_ICON0.png" $W/pkg/ICON0.PNG
make_self_npdrm $W/app.elf $W/pkg/USRDIR/EBOOT.BIN $CID >/dev/null
# The port's own compiled shaders (built from Nebula's, not game data): without them a fresh install draws everything on
# the PPU (12 fps).
cp "$(dirname "$0")/programs/programs.bin" "$(dirname "$0")/programs/vprograms.bin" $W/pkg/USRDIR/
# The packs the host prefers (host.c host_programs_path / host_vprograms_path): constants folded, and the vertex programs
# compiled with cgcomp's swizzle fix (the skies).
cp "$(dirname "$0")/programs/programs3.bin" "$(dirname "$0")/programs/vprograms4.bin" "$(dirname "$0")/programs/vprograms5.bin" $W/pkg/USRDIR/
sfo --title "$TITLE" --appid "$ID" -f $P/bin/sfo.xml $W/pkg/PARAM.SFO
pkg --contentid $CID $W/pkg/ "$OUT" >/dev/null
rm -rf $W
ls -l "$OUT"
