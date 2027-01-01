# Nebulega - Nebula for the PS3

**Port by: Gadega** · version **0.3.0-alpha**

> ### Native 1080p at 60 fps
> Super Mario Galaxy drawn at a full 1920x1080 and 60 frames per second on a real PS3, with even frame times,
> in almost every galaxy.

Nebulega runs **Super Mario Galaxy** natively on the PlayStation 3. It is built on
[Nebula](https://github.com/keepvaibin/nebula), the native PC port of the game's decompilation, with a PS3 host
written for the console: RSX rendering at 1080p, heavy work on the SPUs (audio, skinning, animation, shadow rays,
draw commands), DualShock 3 and PS Move input, and real PS3 saved data.

> **This is an alpha.** It is playable from start to finish of what has been tested and holds 60 fps at 1080p almost
> everywhere, but a few busy scenes still dip and some effects are still wrong. See [Known issues](docs/KNOWN_ISSUES.md).

**No game files are included or distributed.** You need your own copy of Super Mario Galaxy (USA, `RMGE01`) as a disc
image you dumped yourself. The converter turns it into the files the port reads; nothing of the game ships with
Nebulega.

## What you get

- `Nebulega.pkg`: the port, installed like any homebrew package (HEN or CFW).
- `Nebulega-Converter-Windows.zip`: turns your disc image into the port's game file in one step.
- The full source of the port and of the Nebula code it builds (`port/`, `nebula/`), GPL-3.0.

## Quick start

1. Install `Nebulega.pkg` on your PS3.
2. On a PC, drop your Super Mario Galaxy disc image onto `nebulega_convert.exe` and choose **1 (FTP)**.
3. Send the resulting `game.pak` by FTP to `/dev_hdd0/game/SMGP00001/USRDIR/` and start Nebulega.

The full, step-by-step tutorial (FTP and USB) is in **[docs/INSTALL.md](docs/INSTALL.md)**.

## Status

| Area | State |
|---|---|
| Boot, file select, saving | Works. Each game file is its own PS3 save, with its character's head as the icon. |
| Gameplay | Playable. Spin by Square or by shaking the controller; Ray and Star Ball steering by stick. |
| Graphics | Most galaxies render correctly, skies and glow included; some effects are missing or wrong (see the known issues). |
| Frame rate | 60 fps at 1080p almost everywhere with even frame times; a few busy scenes still dip (see the known issues). |
| Audio | Music and effects on the SPUs. |
| Resolution | 1080p by default (480p and 720p too, and lower internal resolutions). |
| Cutscenes | Play with their sound (some pictures skipped in busy moments). |
| Install | First-start setup screen: game file by FTP (recommended) or from a FAT32 USB drive (~4 minutes). |

## Documents

- [Install tutorial](docs/INSTALL.md)
- [Known issues](docs/KNOWN_ISSUES.md)
- [Roadmap](docs/ROADMAP.md)
- [Building from source](docs/BUILDING.md)
- [Developer notes](port/docs/DEVELOPER_NOTES.md) (technical history of the port)

## Credits

- **Gadega**: the PS3 port (Nebulega), and Ship of Gadeguion, whose PS3 groundwork it reuses.
- **Nebula** (keepvaibin and contributors): the native port this is built on.
- **Petari** (the Super Mario Galaxy decompilation project) and its contributors.
- **PSL1GHT** and the ps3dev toolchain.
- **Mayo1970**: the Nebulega logo (the Luma in the XMB before the game files are installed).
- The setup screen's picture is the **NASA, ESA, CSA, STScI** Webb image "Cosmic Cliffs" (public domain); its font is
  **Orbitron** by Matt McInerney (SIL Open Font License, `port/assets/setup/OFL.txt`).

## Legal

Nebulega is not affiliated with or endorsed by Nintendo or Sony. Super Mario Galaxy is a trademark of Nintendo. This
project contains no game assets; you must own the game and dump it yourself.

The port's code and the Nebula code in `nebula/` are under the GNU General Public License v3.0 (see `LICENSE`); the
game code from the decompilation is released by its authors as described in `nebula/README.md`. Third-party notices
are in `nebula/THIRD-PARTY-NOTICES.md`.
