# Known issues (0.1.0-alpha)

Everything below is known and tracked. When you report a problem, attach `USRDIR/smg.log` from the start where it
happened (the previous start's is `smg.prev.log`).

## Performance

- **Busy scenes drop to 40-50 fps.** The game's own work and the port's rendering share the PS3's main processor
  core, and together they need more than one frame in big views (Honeyhive's opening view, Freezeflame, Gusty
  Garden). Quieter places hold 60. This is the main work for the next versions (see the [roadmap](ROADMAP.md)).
- **Uneven frame times.** Even where the average is 60, some frames take longer, which shows as small stutters.
- **The first seconds after a warp are slower** while the galaxy's textures and models are prepared for the RSX.
- **1080p is experimental.** Output and internal resolution at 1080p use far more video memory; text, textures or
  resolution switches can fail. 720p is recommended.

## Graphics

- **Matter Splatter Galaxy:** the background turns black in some frames and places (for example going down the green
  pipe); most of the time it is right.
- **Missing distant scenery:** in Gusty Garden and some other galaxies the sky shows but distant background objects
  do not.
- **Good Egg Galaxy:** a thin horizontal line can show across the horizon.
- **Ice and crystals** reflect light differently from the original as the camera moves; some transparent objects
  flicker slightly when the camera moves.
- **Bubble Breeze's bubble** may still look opaque (a fix is in this version but not yet confirmed).
- **Grass fur** (for example on Dino Piranha's planet) is not drawn yet.
- Some water and screen effects are still approximations.

## Memory

- The PS3 has about 210 MB for the game; the largest galaxies come close to it. Warping between many big galaxies in
  one session has run out of memory in testing (the game then exits to the XMB with a message in the log).

## Install and saves

- **USB drives must be FAT32** (the converter cuts the game file into pieces for it). NTFS and exFAT drives are not
  read yet. FTP has no such limit and is recommended.
- A game file using a **Mii** as its icon gets the game's icon in the Saved Data list (Mii faces are not drawn).
- Only the **USA** version (`RMGE01`) has been tested. The converter recognises others but they are untested.

## Other

- The **PS Move mode** is experimental.
- The **debug menu** (R3, when enabled in the settings) is for testing and can change how the game is drawn; leave
  its switches as they are unless asked to change one.
- The converter is provided for **Windows**. On macOS and Linux it builds from source, together with Nebula's
  importer (see [Building](BUILDING.md)).
