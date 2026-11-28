# Known issues (0.2.0-alpha)

Everything below is known and tracked. When you report a problem, attach `USRDIR/smg.log` from the start where it
happened (the previous start's is `smg.prev.log`).

## Graphics

- **Crystals** (the Toads trapped in crystal in Peach's Castle Garden, and crystals elsewhere): their refraction of
  what is behind them looks **pixelated / blocky**, and colours on some of their faces can shift as the camera moves.
- **Peach's Castle windows** show one flat colour instead of their reflection.
- **The pole with three stars** in Peach's Castle Garden looks wrong.
- **Galaxy skies and space backgrounds** are inaccurate in many galaxies (wrong or missing parts of the backdrop).
- **Title screen:** the planet below the logo shows with less cloud detail than on the Wii, and glow (bloom) effects
  are not drawn anywhere yet.
- **Matter Splatter Galaxy:** the background turns black in some frames and places (for example going down the green
  pipe); most of the time it is right.
- **Missing distant scenery:** in Gusty Garden and some other galaxies the sky shows but distant background objects
  do not.
- **Good Egg Galaxy:** a thin horizontal line can show across the horizon.
- **Honeyhive's waterfall** and some other water and screen effects are still approximations.
- **Bubble Breeze's bubble** may still look opaque.
- **Grass fur** (for example on Dino Piranha's planet) is not drawn yet.

## Display

- **At 1080p, a black or frozen picture after the XMB or a system notification.** When the output resolution differs
  from the internal one (1080p output, or the setup screen, which shows itself at 1080p), opening the XMB or a system
  pop-up such as "the battery for controller 1 is low" can leave the picture frozen or black while the game keeps
  running. **At 720p (the default) this is fixed.** Use 720p until it is fixed for 1080p too.
- **1080p is experimental** in general: it uses far more video memory, and text, textures or resolution switches
  can fail.

## Cutscenes

- Cutscenes now play with their sound, but in busy moments some pictures are skipped (each takes ~10 ms to decode
  on the main processor), so motion is not always smooth.

## Saves

- **Saving makes the screen go black for a moment.** The PS3's save system takes the screen while it writes.
- **The first start after installing this version** reads every save from the PS3 once (a black screen of up to
  ~10 seconds before the title). Later starts read the port's own copy of the saves (`USRDIR/save_mirror.bin`) and
  reach the title at once.
- **Saves changed outside the game are not noticed.** If you delete, copy or restore a Super Mario Galaxy save in
  the XMB's Saved Data, delete `USRDIR/save_mirror.bin` too, so the next start reads the PS3 saves again.
- A game file using a **Mii** as its icon gets the game's icon in the Saved Data list (Mii faces are not drawn).

## Performance

- **Busy scenes drop to 40-50 fps.** The game's own work and the port's rendering share the PS3's main processor
  core, and together they need more than one frame in big views (Honeyhive's opening view, Freezeflame, Gusty
  Garden). Quieter places hold 60. This is the main work for the next versions (see the [roadmap](ROADMAP.md)).
- **Uneven frame times.** Even where the average is 60, some frames take longer, which shows as small stutters.
- **The first seconds after a warp are slower** while the galaxy's textures and models are prepared for the RSX.

## Memory

- The PS3 has about 210 MB for the game; the largest galaxies come close to it. Warping between many big galaxies in
  one session has run out of memory in testing (the game then exits to the XMB with a message in the log).

## Install

- **USB drives must be FAT32** (the converter cuts the game file into pieces for it). NTFS and exFAT drives are not
  read yet. FTP has no such limit and is still the fastest way.
- **Opening the XMB during the USB copy slows the copy** until you close it (on purpose, so the XMB stays usable).
- Only the **USA** version (`RMGE01`) has been tested. The converter recognises others but they are untested.

## Other

- The **PS Move mode** is experimental.
- The **debug menu** (R3, when enabled in the settings) is for testing and can change how the game is drawn; leave
  its switches as they are unless asked to change one. With it enabled, **L3** saves test screenshots
  (`USRDIR/smg_l3_*.bmp`, a short pause while it does).
- The converter is provided for **Windows**. On macOS and Linux it builds from source, together with Nebula's
  importer (see [Building](BUILDING.md)).
