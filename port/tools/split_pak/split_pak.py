#!/usr/bin/env python3
"""split_pak.py: the same as split_pak.c, for macOS and Linux (Python 3, no packages).

game.pak cut into pieces of at most 2 GB (game.pak.000, .001, ...) and game.pak.parts beside them, for a FAT32 USB
drive: the PS3 port's setup screen copies the pieces, checks each CRC-32, and joins them into game.pak on the console.

Usage: python3 split_pak.py <game.pak> [output folder]
"""
import os
import sys
import zlib

PIECE = 2000 * 1024 * 1024
BLOCK = 8 << 20


def main() -> int:
    if len(sys.argv) < 2:
        print(__doc__)
        return 1
    src = sys.argv[1]
    folder = sys.argv[2] if len(sys.argv) > 2 else (os.path.dirname(os.path.abspath(src)) or ".")
    lines = ["SMGPAK1"]
    total = 0
    with open(src, "rb") as f:
        part = 0
        while True:
            block = f.read(BLOCK)
            if not block:
                break
            name = "game.pak.%03d" % part
            crc, size = 0, 0
            with open(os.path.join(folder, name), "wb") as out:
                while block:
                    out.write(block)
                    crc = zlib.crc32(block, crc)
                    size += len(block)
                    total += len(block)
                    print("\r%s: %d MB   " % (name, size >> 20), end="", flush=True)
                    if size >= PIECE:
                        break
                    block = f.read(min(BLOCK, PIECE - size))
            print("\r%s: %d MB, CRC-32 %08x" % (name, size >> 20, crc & 0xFFFFFFFF))
            lines.append("part %s %d %08x" % (name, size, crc & 0xFFFFFFFF))
            part += 1
            if size < PIECE:
                break
    with open(os.path.join(folder, "game.pak.parts"), "w", newline="\n") as m:
        m.write("\n".join(lines) + "\n")
    print("Done: %d MB in pieces, and game.pak.parts." % (total >> 20))
    print("Copy the game.pak.* files to a FAT32 USB drive (its root or one folder down), plug it into the PS3 and start the port.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
