# Roadmap

What is planned after 0.3.0-alpha, most important first.

## A locked 60 fps everywhere

0.3.0 holds 60 fps at 1080p almost everywhere. What is left:

- **Bowser's Galaxy Reactor boss:** skip the objects hidden behind the arena (occlusion culling), or build the
  frame's draw list on the SPUs.
- **Sea Slide, Bonefin and Loopdeeswoop:** the last RSX-heavy water and particle moments.
- **No preparation during play:** everything a galaxy needs ready before its first frame, for steady frame times
  (Freezeflame's first effects, stage starts).

## HD texture pack

- We are researching whether the **HD texture pack** mod for Super Mario Galaxy can work with Nebulega (memory and
  video memory are the limits to work out on the PS3).

## Graphics

- Crystals as on the Wii.
- The star pole in Peach's Castle Garden.
- Reflections on transparent objects (Rolling Gizmo's ball and others).
- Matter Splatter's revealed path in every frame.
- The Good Egg horizon line.
- Grass and bee fur, and the remaining effects that need RSX shaders.

## Install and quality of life

- **NTFS USB drives** read by the setup screen (no splitting needed).
- Saving without the black moment, and saves changed in the XMB noticed without deleting `save_mirror.bin`.
- Smoother cutscenes (picture decoding off the main processor).
- The Ray's twist shown on screen (left stick).
- Converter builds for **macOS and Linux**, with a simple window.
- **Animated save icons** (the file's character head turning, as on the file select screen).
- More game versions tested (Europe, Japan, Korea).

## Later

- Mii faces drawn for save icons.
- Wider mod support as Nebula has on PC.
