# Building Nebulega from source

Tested on Linux (Ubuntu under WSL2). The repository holds two trees side by side:

- `port/`: the PS3 host (rendering, audio, input, saves, setup screen) and the build scripts;
- `nebula/`: the Nebula code the port builds (the game module and the importer), with the PS3 changes.

## Requirements

- The **ps3dev / PSL1GHT** toolchain at `/usr/local/ps3dev` (ppu-gcc 7.2, spu-gcc, `make_self_npdrm`, `pkg`,
  `sfo`, `sprxlinker`), with **zlib** in its port libraries.
- **clang 21** (the game module is compiled with clang for the PPU's ABI).
- **Rust** (stable), for Nebula's importer.
- **Python 3**.

## 1. The shader compiler

The port uses a fixed `cgcomp` (PSL1GHT's, with its register packing fixes); it needs NVIDIA's Cg compiler library:

```sh
cd port/tools/cgcomp
./cgdll-installer.sh   # fetches NVIDIA's Cg toolkit library for cgcomp
make
```

## 2. The game module

```sh
cd port
./compile_ps3.sh          # Nebula's game code for the PPU -> build-ps3-cpu/obj (several minutes)
```

## 3. The host, the EBOOT and the package

```sh
./build_ps3_host.sh       # -> build-ps3/EBOOT.BIN (and the ELF with symbols)
./ps3_pkg.sh build-ps3/smg_nebula.elf Nebulega.pkg SMGP00001 "Nebulega"
```

A release build shows its version on the setup screen: `NEBULEGA_VERSION=0.1.0-alpha ./build_ps3_host.sh`.

`programs/programs.bin` and `programs/vprograms.bin` (the compiled shader packs the package installs) are included;
`tools/build_programs.sh` makes them again from Nebula's programs.

## 4. The converter

```sh
cd nebula && cargo build --release -p nebula-import          # nebula-import (reads disc images)
cd ../port/tools/converter && cc -O2 -o nebulega_convert nebulega_convert.c
# put nebula-import next to nebulega_convert, then: ./nebulega_convert "<disc image>" --ftp
```

For Windows, the release builds both with Zig as the cross-compiler and linker
(`zig cc -target x86_64-windows-gnu`, and `cargo build --target x86_64-pc-windows-gnu` with Zig as the linker).

`port/tools/split_pak/` has the stand-alone splitter (C and Python) for a `game.pak` made another way.
