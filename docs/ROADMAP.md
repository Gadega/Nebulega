# Roadmap

What is planned after 0.2.0-alpha, most important first.

## A locked 60 fps

The measurements behind this are in the logs: in the busiest views the game thread needs ~16 ms and the render
thread ~15 ms a frame, on one shared core.

- **Animation on the SPUs:** every animated model's pose computed by the SPUs in parallel at the start of a frame,
  instead of on the main processor one model at a time (~5 ms a frame in Honeyhive).
- **Recorded draw commands:** each static model's RSX commands recorded once and replayed with only its position
  updated, as the Wii does with display lists (~12 µs a draw today).
- **The remaining per-vertex work on the main processor** moved to the SPUs or the RSX.
- **No preparation during play:** everything a galaxy needs ready before its first frame, for steady frame times.
- **A small frame buffer** (one frame queued) to absorb the occasional slow frame.
- **1080p made stable** (video memory use reduced).

## Graphics

- Crystal refraction without the blocky look; Peach's Castle windows and the star pole drawn right (textures placed
  from the world position: the port does not give the RSX the game's world matrices yet).
- Galaxy skies and space backgrounds as on the Wii.
- No black or frozen picture after the XMB or a system pop-up at 1080p (fixed at 720p in 0.2.0).
- Glow (bloom) passes.
- Matter Splatter's background in every frame.
- Distant scenery in Gusty Garden and other galaxies.
- The Good Egg horizon line.
- Ice and crystal reflections matching the original; no flicker on transparent objects.
- Grass fur and the remaining effects that need RSX shaders.

## Install and quality of life

- **NTFS USB drives** read by the setup screen (no splitting needed).
- Saving without the black moment, and saves changed in the XMB noticed without deleting `save_mirror.bin`.
- Smoother cutscenes (picture decoding off the main processor).
- Converter builds for **macOS and Linux**, with a simple window.
- **Animated save icons** (the file's character head turning, as on the file select screen).
- More game versions tested (Europe, Japan, Korea).

## Later

- Mii faces drawn for save icons.
- Texture-pack and mod support as Nebula has on PC.
