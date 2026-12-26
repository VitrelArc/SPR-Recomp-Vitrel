# Frame generation (experimental)

> [!NOTE]
> The built-in 2x is inherited from DKB Recomp and measured on Bananza; also run on *Splatoon Raiders*, under FIFO and
> with immediate presentation, on a 360 Hz display (AMD). FSR 3 and FSR 4 are for *Splatoon Raiders* only.

Off by default. Code: `runtime/vk_framegen.c`, pacing arithmetic in `runtime/fg_pace.h`, shaders in `runtime/shaders/fg_*.comp`, AMD's FSR in `runtime/vk_ffx.c` with its inputs from `runtime/vk_frame_inputs.c` and `runtime/vk_object_motion.c`.

## What it does

One extra frame for each pair of game frames, always. The setting chooses what makes it: the built-in passes (`2x`), AMD's FSR 3 (`fsr3`) or AMD's FSR 4 (`fsr4`). The present thread, for the built-in passes:

1. The cropped window texture is copied into an RGBA8 history image and reduced to quarter-size luma.
2. Block matching of that luma against the previous frame's gives one motion vector per 16x16 pixels (within +-32 pixels), followed by a 3x3 median.
3. The made frame (t = 0.5) blends the previous frame moved forward and the new one moved back along the vectors.

The made frame is shown first, and the game's own frame half an interval later. The interval is an exponential average of the gaps between game frames. Both frames go through the normal present chain (colour, FSR, SMAA, HDR, overlay).

## Turning it on

In the menu under Frame gen & upscaling, or `frame_gen = 2x`, `fsr3` or `fsr4` in `dkb.ini`, or `TOTK_FRAME_GEN` in the environment. It can be changed while running; turning it off frees the images.

## FSR 3 and FSR 4

AMD's code makes the frame in step 3 from the last two pictures, the scene's depth, the motion of the camera and of solid objects and the picture before the HUD was drawn, so the HUD stays still. Pacing and presenting are the same as with `2x`; AMD's swapchain is not used.

**Files.** They are AMD's and not part of this project. The menu can download them (Advanced > Files for FSR and DLSS, see [raiders-upscaling.md](raiders-upscaling.md)), or take these two by hand from the `signedbin` folder of AMD's FSR SDK 2.4.0 and put them into a folder named `fsr` next to the program:

- `amd_fidelityfx_loader_vk.dll`
- `amd_fidelityfx_framegeneration_vk.dll`

They need Microsoft's Visual C++ runtime. They are loaded by their full path only, not from the current folder or `PATH`. Windows only.

**What runs where.** FSR 4 runs on the GPUs AMD's DLL offers it for (tested: Radeon RX 9070 XT). Elsewhere `fsr4` uses FSR 3, and `fsr3` uses the built-in 2x when AMD's files are missing or refuse. The log has one `fg: fsr:` line for each such step, and the full performance overlay names what makes the frames.

**The first time.** The driver compiles AMD's shaders, which took 10 to 14 seconds for FSR 4 on the test machine, later 0.1 to 1 second. That happens on a thread of its own; the built-in 2x makes the frames meanwhile. Closing the game waits for it.

**When the built-in 2x stands in**, so that the pace stays even:

- while AMD's set-up runs;
- in frames without a 3D scene (menus, loading);
- for one frame after AMD's history broke: a gap, a camera cut, another render size, a frame the built-in passes made. AMD's code sees that frame with its reset flag, and its picture is not shown.

**The picture before the HUD** must have the size of the shown picture, since AMD's code compares the two pixel by pixel. If it has not, FSR goes without it and one log line gives both sizes; FSR 3 then drags the HUD along with the scene behind it, FSR 4 mostly does not. In play the sizes matched at every resolution tried (1080p, 1440p, 2160p and 21:9); they differ for a few frames while a scene loads, when the game itself draws a very small picture.

**Object motion** (`object_motion`, under Frame generation in the menu: off without FSR, on by itself with FSR 3 or FSR 4 unless it was turned off there). The game has no motion vectors. Those of the camera follow from the scene's depth. For what moves by itself, the runtime notes the matrices of every solid mesh of the scene, finds the same mesh in the frame before, and draws the ones that moved once more, with both sets of matrices, into the motion image. Left with the camera's motion: effects, ink and splashes, meshes the game draws many times in one draw, objects that just appeared or were put somewhere else, and the small sway of plants and cloth. Every 1800 frames a log line `inputs: motion of objects` gives the counts and the time it takes the replay thread. With `0` none of this runs, unless a [3D upscaler](raiders-upscaling.md) that needs it does.

**Memory.** By the driver's count, FSR 4 takes about 600 MB of graphics memory and FSR 3 about 1.7 GB, hardly less at smaller sizes: most of it is a fixed reserve of AMD's Vulkan code, which its own memory query leaves out and which cannot be configured. FSR 3 gives it back when it is turned off. FSR 4 keeps it until the game is closed: destroying its context corrupts the heap inside AMD's driver (4.0.2 with driver 26.11.2, see the top of `runtime/vk_ffx.c`). A context is kept for each of the first four picture sizes; further sizes use FSR 3.

**Cost.** GPU time on an RX 9070 XT at 2560x1440: FSR 4 1.7 ms, FSR 3 2.2 ms per game frame, plus the inputs.

## Requirements

Without these, no made frames are produced (one log line says why) and presentation is unchanged:

- Not TotK, which keeps its back-edge pacing (Bananza and *Splatoon Raiders* qualify).
- Present mode `mailbox` or `immediate` (`TOTK_VK_PRESENT`), or `fifo` / FIFO relaxed when the display refresh is at least
  2.1 times the game's rate (`fg_pace.h` `fg_pace_fifo_ok`: 126 Hz for a game at 60 fps). Each FIFO present waits one
  refresh at most, so the two presents of a game frame fit; below that the log names the refresh and the rate needed,
  and the rate is followed while refused. AMD's driver has no mailbox: `mailbox` falls back to FIFO relaxed there.
- Window texture format 8-bit UNORM (RGBA8 or BGRA8) with blit-source support.
- With the game's own HDR output the frames are made from its Rec. 2020 PQ picture in RGB10A2: PQ steps are about even to
  the eye, as sRGB's are, and AMD's code is told the transfer function. A GPU that cannot write that format gets none.

If set-up fails (missing push descriptors, format support, pipeline or image creation, fence timeout, submit failure), the pass turns itself off for the session.

## When a made frame is skipped

- No history: the first frame, after a hitch, a crop change, or after a skip for the reasons above.
- Hitch: more than 100 ms since the previous game frame (loading, pause). The history starts again.
- Crop change: the window texture crop size changed; images are rebuilt and the history starts again.
- Over refresh: with `mailbox`, 2 / interval exceeds the monitor refresh by more than 5%. With `immediate`, where presents never wait, only when the game's own rate, 1 / interval, does: a 360 Hz monitor gets made frames up to 378 fps of the game. (60 Hz is assumed if the refresh is unknown.)

A skipped frame is shown as the game's frame alone.

## Log line

Every 5 seconds:

`fg: 5.0 s: real R fps, shown S fps, made N; skipped: no history A, hitch B, over refresh C, crop D; real cut short E; late >2 ms F`

- real: game frames per second.
- shown: real plus made frames per second.
- made: made frames in the period.
- skipped: made frames not produced, by reason (see above).
- real cut short: the game's frame was flipped before its half-interval wait ended because a newer frame was already waiting.
- late >2 ms: the game's frame flipped more than 2 ms after its due time.

A second line gives the spacing of the shown frames: the gaps between flips against half the interval (mean, the share
more than 2 ms off, the 99th percentile) and the time the present calls of a job took.

With FSR one more line says how many of the made frames were AMD's, and why the others were not: `fg: 5.0 s: made by FSR N; by the built-in 2x: FSR not ready A, no inputs B, its history restarted C`

## Known limits

- The overlay is drawn last on every shown frame and is never interpolated. The game's own UI is part of the picture the built-in 2x makes its frame from; FSR gets the picture without it.
- The motion FSR gets is that of the camera and of solid objects. For effects, shots without a mesh and ink splashed on the screen it is wrong, and AMD's optical flow has to find the motion; the edges of such things can smear.
- Input latency is unchanged: the made frame is not newer than the real one.
- Extra GPU cost: a blit, luma, block matching, median and synthesis pass per game frame.
- Experimental: artifacts around fast or occluded motion are expected.
- Under FIFO it needs a display of at least 2.1 times the game's rate; a 60 Hz or 120 Hz display gets no made frames
  at a game rate of 60.
- The performance overlay's frame rate counts game frames only; while frames are being made it adds the shown rate next to it, as the `fg:` line does. When the game runs too fast for 2x on the display, the full overlay says `Frame gen paused: above N fps` instead. N is the display's refresh divided by 2.1 under FIFO, half the refresh plus 5% under mailbox, and the refresh plus 5% under immediate (171, 189 and 378 fps at 360 Hz).

## Attribution

The shaders and the approach come from Hookshot (<https://github.com/NotRexed/Hookshot>, GPL-3.0). AMD's API headers are in `runtime/third_party/fidelityfx` (MIT). See `THIRD_PARTY_NOTICES.md`.
