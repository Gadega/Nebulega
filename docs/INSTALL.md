# Installing Nebulega

You need:

- A PS3 that runs homebrew (**HEN** or **CFW**).
- Your own **Super Mario Galaxy (USA, RMGE01)** disc image, dumped from your own disc: `.iso`, `.rvz` or
  `.wbfs` (a single `.wbfs` file; join a split `.wbfs` + `.wbf1` pair into one first).
- A Windows PC (macOS and Linux: see [Building from source](BUILDING.md) for the converter).
- About **9 GB** free on the PC while converting, and **5 GB** free on the PS3's hard drive.
- Either an **FTP connection** to the PS3 (recommended) or a **FAT32 USB drive** of at least 5 GB.

> **FTP or USB?** Use FTP if you can. Copying 4.3 GB from a USB drive with the PS3's USB 2.0 takes a long time; FTP
> over your network is much faster and the file goes straight where it belongs. Both are supported.

---

## Step 1: install the package

1. Copy `Nebulega.pkg` to a USB drive (or send it by FTP to `/dev_hdd0/packages/`).
2. On the PS3: **Game → Package Manager → Install Package Files** (with HEN enabled), choose `Nebulega.pkg`.
3. A **Nebulega** icon appears under **Game** (a plain "SMG PS3 PORT" card for now).

## Step 2: convert your disc image (on the PC)

1. Unzip `Nebulega-Converter-Windows.zip`. Keep `nebulega_convert.exe` and `nebula-import.exe` together.
2. **Drag your disc image onto `nebulega_convert.exe`.**
3. It asks how you will copy the files:
   - type **1** and Enter for **FTP** (recommended): you get one file, `game.pak` (4.3 GB);
   - type **2** and Enter for **USB**: you get `game.pak.000`, `game.pak.001`, `game.pak.002` and `game.pak.parts`
     (FAT32 cannot hold a 4.3 GB file, so it is cut into pieces the PS3 joins again).
4. Wait. Checking the disc takes seconds, making the game file a few minutes. Everything lands in a folder named
   **`Nebulega files`** next to your disc image.

From a command prompt you can also run `nebulega_convert.exe "<disc image>" --ftp` (or `--usb`).

## Step 3a: copy by FTP (recommended)

1. On the PS3, start an FTP server: **webMAN MOD** runs one on its own once installed (port 21); multiMAN and
   IRISMAN have one too.
2. Find the PS3's IP address: **Settings → Network Settings → Settings and Connection Status List**.
3. On the PC, open an FTP client (for example **FileZilla**) and connect to that address, port **21**, no user name
   or password (anonymous).
4. Go to **`/dev_hdd0/game/SMGP00001/USRDIR/`** on the PS3 side.
5. Upload **`game.pak`** from `Nebulega files` into that folder. Leave everything already there as it is.
6. Start **Nebulega** on the PS3. (If its setup screen is already open, it notices the upload and waits until it has
   finished; then press **START** to play.)

## Step 3b: copy from a USB drive

1. Format a USB drive as **FAT32** (exFAT and NTFS are not read by the PS3).
2. Copy the **`Nebulega files`** folder to the drive (or just the four files in it: `game.pak.000`, `.001`, `.002`
   and `game.pak.parts`). The files can be on the drive's top level or inside one folder.
3. Start **Nebulega** on the PS3. The setup screen appears because the game file is not installed yet.
4. Plug the drive in. The copy starts by itself: a progress bar shows how far it is, how fast it goes (about
   17-20 MB/s, roughly 4 minutes) and how long is left. Each piece is checked as it is copied; a damaged piece or a
   removed drive is reported and the copy waits for you again. Opening the XMB during the copy slows it down until
   you close it.
5. When it reaches 100 %, press **START** to play. The USB drive is not needed after that.

On the setup screen, **Triangle** searches the USB drives again at once (or tries again after an error), **SELECT**
goes back to the XMB (during a copy it stops it and removes the half-copied file), and **START** starts the game once
the files are there. The screen shows itself at 1080p when the TV takes it and fits any PS3 resolution.

## Step 4: the first start

- The game's XMB icon becomes the Super Mario Galaxy logo and its name **Super Mario Galaxy**, both made on your
  console from your own game files (go back to the XMB once to see them).
- Your saves are real PS3 saved data: each file of the game is its own entry under **Game → Saved Data Utility
  (PS3)**, with the head the file uses in the game as its icon. A copy of the whole save is also kept in the game's
  folder.

## Controls

| DualShock 3 | Wii |
|---|---|
| Left stick | Nunchuk stick |
| Cross | A |
| Circle or R2 | B |
| Square, or shake the controller | Spin |
| Triangle | 1 |
| L1 | C |
| R1 or L2 | Z |
| START | + |
| D-pad | D-pad |
| Right stick | Pointer (Star Bits) |
| SELECT | HOME |

The port's own **Settings** menu holds sound, resolution, frame rate, shake-to-spin sensitivity, rumble and stick
sensitivity, and the experimental **PS Move** mode (the Move as the Wii Remote, the DualShock 3 as the Nunchuk).
The game starts at 1080p when the TV takes it. The **Performance overlay** (frame times in the corner) is off by
default; turn it on in the same menu, next to the resolution, if you want to see it.

## Problems?

- The port writes a log to `/dev_hdd0/game/SMGP00001/USRDIR/smg.log` (and keeps the previous start's as
  `smg.prev.log`). Attach it when you report a problem.
- See [Known issues](KNOWN_ISSUES.md) before reporting.
- If the game file was copied incompletely, delete `game.pak` from `USRDIR` and copy it again.
