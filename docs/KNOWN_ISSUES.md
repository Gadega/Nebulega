# Known issues (0.3.0-alpha)

Everything below is known and tracked. When you report a problem, attach `USRDIR/smg.log` from the start where it
happened (the previous start's is `smg.prev.log`).

## Graphics

- **Crystals** (the Toads trapped in crystal in Peach's Castle Garden, and the crystals in Freezeflame, Gold Leaf,
  Melty Molten and Bowser Jr.'s Airship Armada) still do not look as on the Wii.
- **The pole with three stars** in Peach's Castle Garden looks wrong.
- **Transparent objects' reflections** can look wrong from some angles (for example Rolling Gizmo's ball, whose star
  inside is also too bright).
- **Matter Splatter Galaxy:** in the first seconds after Mario is launched in, the path revealed by the drips may not
  appear, and once it does it can look a bit off.
- **Bigmouth Galaxy:** some underwater effects flash.
- **Title screen:** the planet below the logo shows with less cloud detail than on the Wii.
- **Good Egg Galaxy:** a thin horizontal line can show across the horizon.
- **Honeyhive's waterfall** and some other water and screen effects are still approximations.
- **Fur** (grass fur, for example on Dino Piranha's planet, and the bees' fur) is not drawn yet.
- **Bowser Jr.'s Lava Reactor:** the first seconds may draw some things wrong; it is fine after that.

## Performance

60 fps at 1080p holds almost everywhere. In a replay of a full play-through of all the galaxies, fewer than 1 picture
in 1,000 stays on screen for an extra refresh. The places that still dip:

- **Bowser's Galaxy Reactor**, during the boss fight: short drops when the whole arena is in view (the game draws
  many hidden objects there).
- **Sea Slide** underwater, and short moments in **Bonefin** and **Loopdeeswoop**.
- The **flash when a launch star fires** in Dreadnought can cost a frame.
- The **Magikoopa's spells** in Matter Splatter and Sand Spiral can cause a short drop.
- **Freezeflame:** a short hitch the first time some effects show.
- **Stage starts and warps** still take a moment while the galaxy is prepared (during the fade-in).

## Gameplay

- **Loopdeeloop (the Ray):** the tutorial's "twist the Remote" is done by pushing the **left stick fully** to the side;
  nothing on screen says so.

## Display

- If the picture ever stays black or frozen after the XMB or a system pop-up, please report it with `smg.log`.

## Cutscenes

- Cutscenes play with their sound, but in busy moments some pictures are skipped (each takes ~10 ms to decode on the
  main processor), so motion is not always smooth.

## Saves

- **Saving makes the screen go black for a moment.** The PS3's save system takes the screen while it writes.
- **Saves changed outside the game are not noticed.** If you delete, copy or restore a Super Mario Galaxy save in
  the XMB's Saved Data, delete `USRDIR/save_mirror.bin` too, so the next start reads the PS3 saves again.
- A game file using a **Mii** as its icon gets the game's icon in the Saved Data list (Mii faces are not drawn).

## Memory

- The PS3 has about 210 MB for the game; the largest galaxies come close to it. A very long session with many warps
  between big galaxies may still run out of memory (the game then exits to the XMB with a message in the log).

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
