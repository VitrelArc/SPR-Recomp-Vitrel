# Upscaling the 3D of Splatoon Raiders (experimental)

The game draws its 3D at two thirds of the output on each side and enlarges it with a neural network for the Switch 2,
which a PC cannot run in time. FSR 1 stands in for it: it stretches one frame. The setting *3D upscaler*
(`raiders_upscaler` in `spr.ini`, `SPR_RAIDERS_UPSCALER` in the environment) offers three that collect detail over
several frames instead:

| Value | What runs | Needs |
|---|---|---|
| `fsr1` (default) | FSR 1, as before | nothing |
| `fsr3` | AMD FSR 3: from AMD's file if it is there, else the built-in one | nothing |
| `fsr4` | AMD FSR 4 | Windows, AMD's file below and a Radeon AMD's file offers it for (tested: RX 9070 XT); elsewhere FSR 3 runs |
| `dlss` | NVIDIA DLSS | Windows, a GeForce RTX and NVIDIA's file below; elsewhere FSR 1 runs |

A change applies at once. The settings file of another build of SPR Recomp may choose `fsr3` or `dlss` with `upscaler`; that is
read as `raiders_upscaler` when this one is not set.

The built-in FSR 3 is version 3.1 from the source of AMD's FidelityFX SDK 1.1.4 (`runtime/third_party/FidelityFX`, MIT). It runs
on any graphics card the game runs on, on Linux too, and needs about 250 MB less graphics memory than AMD's file. **On Linux and on
the Steam Deck it has not been run yet.**

## The size of the 3D

*3D quality* (`raiders_3d`, `TOTK_RAIDERS_3D`) says how large the 3D is drawn, on each side:

| Value | Name | Of the output | For 2560x1440 | For 3840x2160 |
|---|---|---|---|---|
| `full` | Native AA | 100 % | 2560x1440 | 3840x2160 |
| `game` (default) | Quality | 67 % | 1707x960 | 2560x1440 |
| `balanced` | Balanced | 59 % | 1506x848 | 2259x1271 |
| `performance` | Performance | 50 % | 1280x720 | 1920x1080 |
| `ultra` | Ultra Performance, in the menu at 2160p only | 33 % | 854x480 | 1280x720 |

With `full` nothing is left to enlarge: FSR 3, FSR 4 and DLSS then only smooth the edges (NVIDIA calls that DLAA). It is made
at the start, because its render targets need a larger heap. The others change while playing. The HUD always has the output's
size. Fewer pixels help where the graphics card is the limit. In raids that is mostly the processor.

Three things are separate: the 3D and its upscaler, the game's picture (`raiders_res`), and the scaling of that picture to
the window (`upscaler`: FSR 1 or bilinear). The menu shows them in this order, with the three sizes above them.

## The files

They belong to AMD and NVIDIA and are not part of this project. *Advanced > Files for FSR and DLSS* in the menu (F1)
downloads them from the makers' own pages on GitHub, one fixed version of each, and puts a file in place only when its
SHA-256 is the expected one (`runtime/vendor_files.c`). The program connects to nothing before a download is accepted
there. Files that are already in place are not touched. By hand:

- **FSR** (Windows only, for FSR 4 and AMD's own build of FSR 3): `amd_fidelityfx_loader_vk.dll` and
  `amd_fidelityfx_upscaler_vk.dll` from the `signedbin` folder of AMD's FSR
  SDK 2.4.0, in a folder named `fsr` next to the program (frame generation takes its files from there too).
- **DLSS:** `nvngx_dlss.dll`, version 310.5 or later, next to the program: from NVIDIA's DLSS SDK or from a game that
  ships it. NVIDIA's driver brings the rest. Put the file there before the program starts: the Vulkan extensions DLSS
  needs are chosen at the start.

When the chosen one cannot run, the menu names the one that does, and `spr.log` has a line starting with `upscaler:`, `fsr3:` or
`dlss:` that says why. What runs is in lines like these:

    upscaler: FSR 3 1707x960 -> 2560x1440, built in, with a mask
    upscaler: FSR 3 1707x960 -> 2560x1440, AMD's file, with a mask
    upscaler: FSR 4 1707x960 -> 2560x1440, AMD's file

## State of DLSS

**Not yet run on an NVIDIA card with this game.** The path was tested up to NVIDIA's own code: `tests/ngx_stand_in.c` is a
library with the entry points of NVIDIA's NGX that checks every parameter, image and size it is given and then only stretches
the picture. The calls into NGX are the ones DKB Recomp uses for Bananza ([dkb-dlss.md](dkb-dlss.md)), where they run on
NVIDIA cards. As there, DLSS gets the picture in an image of exactly the size the 3D was drawn at.

A first test on such a card needs *3D upscaler* on *NVIDIA DLSS* and these lines of `spr.log`: all that start with `dlss:`
or `upscaler:`. `upscaler: DLSS 1707x960 -> 2560x1440` means that it runs.

## How it works

- **Where.** `vk_frame_inputs.c` finds the end of the tone mapping, and `vk_upscale.c` takes the picture there: before the
  game's own anti-aliasing and before the HUD. The result goes into the image the game's upscaler would have written, or,
  with the 3D at full size, back into the picture itself. SDR pictures are sRGB-encoded for DLSS and AMD's files and linear for
  the built-in FSR 3, whose shaders assume that. The game's HDR picture is linear for all of them.
- **Jitter.** Every draw with a depth test into the scene's depth image is moved by a part of a pixel through its viewport,
  along a Halton(2,3) sequence of 16 to 72 places. Full-screen passes stay. A frame is only moved when the frame before it
  went through an upscaler with the same images, so that nothing shakes while none runs.
- **Motion.** The camera's from the scene's depth and the camera block, that of solid objects from their matrices, as for
  frame generation ([dkb-framegen.md](dkb-framegen.md)). Object motion is always on while one of the three runs. Ink
  splashes, effects and swaying plants have the motion of what is behind them.
- **Mask.** FSR 3 is also told where to trust the last frames less. A small pass (`vk_upscale_mask.c`) moves the last frame's
  picture by the motion vectors and compares it with this one. Where they differ, something moved that the vectors do not know
  of. What has right vectors matches and stays out of the mask. `DKB_UPSCALE_MASK=0` turns it off. FSR 4 (4.1.2) does not
  read a mask, by its own answer. DLSS gets none.
- **Textures.** Those of moved draws are read `log2(render / output) - 1` mip levels sharper, as AMD and NVIDIA ask, so
  that the frames hold the detail to collect. `DKB_UPSCALE_BIAS` adds to that, for comparisons.
- **History.** It starts again after a camera cut, a frame without a 3D scene, and a change of the output's size,
  the upscaler or HDR.
- **Render size.** For each view and frame the game asks its own upscaler how large to draw. `recomp/raiders_3d.py` sends that
  one call to `runtime/raiders_3d.c`, which puts the chosen mode's size in place of the answer. The functions are checked by
  their fingerprints. In another game version the modes in between are missing from the menu. FSR keeps its history over such
  a change, DLSS starts again.
- **Sizes.** While a scene loads, the game goes through several output sizes. The upscalers only take the size of the
  picture that is shown, FSR 1 fills in.

FSR is set up on a thread of its own, FSR 1 runs meanwhile. With AMD's files that includes a first frame of nothing: FSR 4 makes its
pipelines in it, about 2 seconds even when the driver has them cached, and the very first time longer.

FSR 4's context is kept until the game is closed and at most four are made (one for each output size, in SDR and in HDR);
beyond that FSR 3 runs. The reason is the same as for its frame generation ([dkb-framegen.md](dkb-framegen.md)).

## Known limits

- Fast effects, ink and other things without motion vectors of their own can smear. With FSR 3 the mask makes that less, it does
  not remove it.
- Graphics memory: about 550 MB for FSR 3 or 4 from AMD's files at 2560x1440, about 300 MB for the built-in FSR 3.

## Tests

- `tests/ffx_upscale_test.py --cc <clang> --fsr <folder>`: FSR 3 and 4 from AMD's files and the built-in FSR 3 on this
  machine's GPU without the game, with a known picture and a known jitter, with and without the mask.
- `tests/upscale_record_test.py --cc <clang> --fsr <folder>`: which upscaler runs with which files, and what each is given, DLSS
  included (with the stand-in).
- `tests/object_motion_test.py --cc <clang>`: the motion of objects with and without jitter.
- `DKB_NGX_CORE=<file>`: an NGX core to load instead of the driver's, on any card. For the stand-in build
  `clang -shared -O2 -o build/tests/ngx_stand_in.dll tests/ngx_stand_in.c -lvulkan-1`; any file named `nvngx_dlss.dll`
  must be next to the program. It writes to stderr, or to the file in `NGX_STAND_IN_LOG`.
