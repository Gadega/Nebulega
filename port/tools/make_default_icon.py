#!/usr/bin/env python3
"""The PKG's ICON0.PNG before the first start: a plain card reading "SMG PS3 PORT" (320x176, transparent corners).

Nothing of the game is in it: the port replaces it on the first start with the logo from the player's own game files
(host/xmb_setup.c). Its letters come from the 5x7 block font below (drawn for this card).
Usage: python3 make_default_icon.py <out.png>
"""
import struct
import sys
import zlib

W, H = 320, 176
FONT = {  # 5 wide, 7 tall; '#' set
    "S": ["#####", "#....", "#....", "#####", "....#", "....#", "#####"],
    "M": ["#...#", "##.##", "#.#.#", "#.#.#", "#...#", "#...#", "#...#"],
    "G": ["#####", "#....", "#....", "#.###", "#...#", "#...#", "#####"],
    "P": ["####.", "#...#", "#...#", "####.", "#....", "#....", "#...."],
    "3": ["#####", "....#", "....#", ".####", "....#", "....#", "#####"],
    "O": ["#####", "#...#", "#...#", "#...#", "#...#", "#...#", "#####"],
    "R": ["####.", "#...#", "#...#", "####.", "#.#..", "#..#.", "#...#"],
    "T": ["#####", "..#..", "..#..", "..#..", "..#..", "..#..", "..#.."],
    " ": [".....", ".....", ".....", ".....", ".....", ".....", "....."],
}


def main() -> None:
    px = [[(0, 0, 0, 0)] * W for _ in range(H)]
    # a rounded card, dark blue at the top to a lighter blue at the bottom
    r = 22
    for y in range(8, H - 8):
        for x in range(8, W - 8):
            cx = min(max(x, 8 + r), W - 9 - r)
            cy = min(max(y, 8 + r), H - 9 - r)
            if (x - cx) ** 2 + (y - cy) ** 2 <= r * r:
                t = (y - 8) / (H - 16)
                px[y][x] = (int(14 + 30 * t), int(28 + 50 * t), int(70 + 90 * t), 255)

    def text(s: str, top: int, scale: int, color) -> None:
        width = len(s) * 6 * scale - scale
        left = (W - width) // 2
        for i, ch in enumerate(s):
            glyph = FONT[ch]
            for gy, row in enumerate(glyph):
                for gx, c in enumerate(row):
                    if c != "#":
                        continue
                    for dy in range(scale):
                        for dx in range(scale):
                            x, y = left + (i * 6 + gx) * scale + dx, top + gy * scale + dy
                            if 0 <= x < W and 0 <= y < H:
                                px[y][x] = color

    text("SMG", 30, 8, (255, 255, 255, 255))
    text("PS3 PORT", 104, 5, (255, 214, 80, 255))
    raw = b"".join(b"\0" + b"".join(struct.pack("BBBB", *p) for p in row) for row in px)

    def chunk(kind: bytes, data: bytes) -> bytes:
        return struct.pack(">I", len(data)) + kind + data + struct.pack(">I", zlib.crc32(kind + data) & 0xFFFFFFFF)

    png = b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", W, H, 8, 6, 0, 0, 0))
    png += chunk(b"IDAT", zlib.compress(raw, 9)) + chunk(b"IEND", b"")
    with open(sys.argv[1], "wb") as f:
        f.write(png)


if __name__ == "__main__":
    main()
