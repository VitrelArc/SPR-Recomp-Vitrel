# SPR Recomp

This is a fork from the main repo, I keep up with new upstream versions, Its updated with my own Clauded up changes, I don't/can't review them myself, as I'm not a dev that would understand them. So its on you, to get you(or your clanker), to review the changes.

Consider that a warning/AI slop disclaimer. 


## This repo has changes that work slightly and or maybe work, there are no releases because it and its changes are not in a releasable/playable state.

Its merely a repo I use to upload changes so I don't lose data, you are free to use my changes in your fork.


I currently test with:
Windows 11
RX 9070XT 
Ryzen 9 9950X3D
32GB DDR5
2560x1440p Native Rendering Scale
No Upscaling
Framegen on, With built in Lossless Scaling type
(FSR, DLSS, XeSS optiscaler version are all planned additions for my fork) 
Uncapped Framerate



Only AMD testing, I have no idea how or if Nvidia cards would run with these changes.



I try to thoroughly test them with 30+ minute tests with stage loading, movement, graphical comparisons, and combat in (most) level types. 
There are still issues mostly slightly graphical and the time I did spend playing was pretty stable with one or two full crashes.



Claude's summary of our changes.



Everything below is on top of upstream 0.3.1 and experimental. A fresh Splatoon Raiders setup now runs with automatic
game speed correction at your monitor's refresh rate (`raiders_tick = auto`, `fps_limit = display`) and 2x frame
generation off by default; any values already saved in `dkb.ini` stay. Every setting can be changed in the F1 menu, in
`dkb.ini` (`key = value`), or in the environment as `TOTK_` plus the key in capitals (`TOTK_FPS_LIMIT=60`).

There are no builds to download here. Build it from source ([docs/building.md](docs/building.md)), or take the commits
you want: each change is a commit of its own on top of upstream, and its message says what it does and what is still
known to go wrong.

**Newest changes** (by commit title)

| Commit | What it fixes | Where | Check |
| --- | --- | --- | --- |
| *Keep signed zeros in fragment shaders on AMD's own drivers* | White streaks on the distant sea on AMD. The game fades the sun glitter out by dividing by zero, and AMD's driver could lose the sign of that zero, which drew the glitter at full strength along the horizon. The sparkle on the near water stays. `TOTK_SIGNED_ZERO=0` is the old way. | `runtime/spirv_float_controls.c`, `gfx_spirv.c` | `tests/signed_zero_spirv_test.py` |
| *Do not copy the raid fog's mesh before every draw on AMD* | Floor 3 of Chowda Buried Ruins started at 25-28 fps on AMD. The mesh of the ground fog was copied for every draw. About 40 to 81 fps in the same fight (frame generation off), same picture. `TOTK_VERTEX_NARROW=0` is the old way. | `runtime/vk_pipeline.c`, `spirv_rewrite.c`, `vk_exec_draw.c` | `tests/vertex_narrow_test.py` |
| *Batch deferred uniform buffer writes at existing pass breaks* | Thousands of small uniform copies a frame go out as one. **This is haoccy0u's work**, [upstream pull request 81](https://github.com/Elie-0066/SPR-Recomp-Project/pull/81), unchanged. `TOTK_UB_BATCH=0` is the old way. | `runtime/vk_ub_batch.h`, `vk_exec_draw.c` | `tests/vk_ub_batch_test.py` |
| *Take no GPU counter query on a Raiders step whose commands are dropped* | Below 60 fps with game speed correction on, squid form stayed slow on ink or fast off it. | `runtime/raiders_tick.c`, `recomp/raiders_timing.py` | `tests/raiders_tick_test.py` |
| *Keep the address range of MapSharedMemory taken* | A rare random crash (about 1 run in 80). A thread stack could land on the controller and touch input memory and take it away when the thread ended. Not specific to this fork's changes. | `runtime/memory.c`, `svc.c` | `tests/shared_map_test.py` |

The other four new commits are small: a test for the game speed correction, `TOTK_UB_BATCH` as a known setting, the
game's own vertex layout in the frame dump, and a corrected note about the overlay.

**What this fork adds**

- **Normal game speed below 60 fps** (`raiders_tick = auto`, on by default; F1 > Advanced > Testing). The game slows
  down when it drops under 60 fps. This runs the game's own logic step up to 4 times per shown frame so it keeps 60
  updates a second, while isolated or paired loading stalls (>= 50 ms) resume with a single step instead of bursting.
  `off`, `once`, and `2`-`4` are available for testing.
- **Frame rates above 60 and live F1 > Screen controls** (`fps_limit = 30..360 | display | unlimited`, default
  `display`, live). Frames without a logic step redraw the current state so game speed stays 60 updates a second; set
  Frame rate limit to `60 FPS` (or Game speed correction to `Off` and restart) to restore original 60 Hz pacing.
- **Frame generation with normal vsync, so it works on AMD** (`frame_gen = 2x`, off by default, live in F1 > Screen).
  It used to make no frames without mailbox present mode, which AMD's driver does not have. Under FIFO it now works when
  the display's refresh is at least 2.1 times the game's frame rate: 126 Hz for 60 fps, 252 Hz for 120 fps.
- **The performance overlay shows both rates** with frame generation on, e.g. `120 fps · 240 shown`, and now reports
  the active Raiders frame limit instead of a hardcoded 60.
- **Hardened command lifetime, clocks, and catch-up sync.** NVN command recordings stay pinned through replay; the world
  clock, `fps:` reporting, and Raiders mouse-camera timeout follow the fixed tick; automatic catch-up waits on the prior
  present before running a second calc so catch-up frames do not overwrite the prior frame's uniform ring data; and a
  redrawn frame skips a re-recorded command list instead of crashing (with fuller crash logs elsewhere).

**Tested** on update 65536 with all of the changes above together, except the white streak fix, which is newer (see under
the table), on the hardware and settings listed at the top: one 25.6-minute session through several stages, a raid stage
included, at native 1440p (`raiders_res = 1440p`, `raiders_3d = full`, `smaa = high`) with `frame_gen = 2x` and
`fps_limit = unlimited` on a 360 Hz display.

| Measured over the whole session | Result |
| --- | --- |
| Real frame rate | 165 fps median, 170 average (menus and loading included) |
| Shown frame rate, with the made frames | 262 fps average |
| Heaviest part, about 70 seconds of the raid stage | 70 real fps average (64 to 76), about 140 shown, longest frame 32 ms |
| Game speed | 60.0 updates a second median; it only fell below 58 around loading |
| Pauses over 50 ms | only around loading (longest 416 ms), except one of 119 ms a few seconds after a stage loaded |
| Stability | clean exit, no errors in the log |

The figures come from the game's own log (`TOTK_TRACE=perf`). Scripted runs of the camp, swimming in ink and a raid stage
also finished cleanly on the same code.

The white streak fix is newer than these figures. Scripted runs of the camp and a raid stage with it on and off showed no
measurable difference in frame rate. A development build with the same fix was then played for 38.7 minutes: nothing
looked wrong, and the log had no errors.

**About these numbers**

Most of this performance comes from the PC it was measured on (Ryzen 9 9950X3D, RX 9070 XT, 32 GB DDR5), which is much
faster than most. Treat the frame rates as fairly arbitrary for any other PC: they show how this build ran on that one
machine, not what to expect on yours. Slower hardware will get lower numbers.

Known issues:
- Slight loading-screen flicker. The stall guard and the catch-up present sync reduced it a lot and none was noticed in the
  session above, but it can still show now and then on the large loading screen. Unknown if it is related to frame
  generation or 1440p rendering.
- Busy raid floors are still much heavier than the rest of the game (about 70 real fps with frame generation on, where most
  of the session above ran at 130 to 170). The CPU side of the renderer is most of what is left.
- With no frame rate limit, frame generation switches itself off whenever the game runs too fast for the display to show
  twice as many frames (above about 171 fps at 360 Hz), and on again below that. A limit under that point keeps it on.
- The raid, sea and crash fixes were only tested on one AMD card (RX 9070 XT) and on Windows.
- Audio crackling/static has been heard in earlier long uncapped sessions with the tick on.
- Forced 2-step test mode (`raiders_tick = 2`) skips the early present wait because it hung at boot (`procFrame 17`,
  cause open); automatic catch-up and other modes are unaffected.
- Frame generation also interpolates the game's own UI, so the HUD can ghost; fast motion can smear; 2x only.
- Above about 190 fps the CPU side of the renderer (NVN-to-Vulkan replay) is the limit.

<a href="https://recomplauncher.com/game/spr-recomp-project"><picture><source media="(prefers-color-scheme: dark)" srcset="https://recomplauncher.com/assets/press/launcher/badge-light.svg"><img alt="Get it on RecompLauncher" src="https://recomplauncher.com/assets/press/launcher/badge-dark.svg" height="48"></picture></a>

## Dont forget to follow the original dev on twitter for updates on futures releases ! : https://x.com/Lyriiiie


Don't join the discord for problems with my build, only if you are running the original or want to speak to others about the recomp in general.

## Join the Discord for help, bug reports and release announcements: https://discord.gg/6XtgJrQ3RR


An unofficial static recompilation of *Splatoon Raiders* (Nintendo Switch 2) into a native Windows x86-64 executable
with a Vulkan renderer. It is a **fork of [DKB Recomp](https://github.com/Lucas-blip-png/dkb-pc-recomp)**, retargeted
from *Donkey Kong Bananza*; DKB Recomp is itself built on [TotK Recomp](https://github.com/valentderah/totk-pc-recomp).
The lifter, Horizon host, and Vulkan backend are largely retained from those projects; this fork adds the Raiders
target, its SDK instruction support, and the work needed for its RomFS, NVN 2 calls, and shaders. Bananza
documentation remains as reference material for shared parts of the pipeline.

The ARM64 game code is translated to C ahead of time and compiled with Clang. At run time, the host implements the
Switch services and answers NVN 2 graphics calls through Vulkan.

**This project is not affiliated with or endorsed by Nintendo. It contains no game code or data: you need your own
copy of the game, and the executable you build from it is for your own use only. Do not share builds.**

**If you are playing on AMD GPUs please see [AMD graphics cards](#amd-graphics-cards).**

(This is also HEAVILY Vibecoded and experimental just so you know, if there is any problem let me know, also yes it was played and tested on a very cheap PC)

## Status

**[Download the latest release](https://github.com/Elie-0066/SPR-Recomp-Project/releases/latest)** (Windows zip and Linux AppImage, no game data). **Early, playable in parts.** The title, the opening cutscene, the character creator, the hub and the first gameplay
zone render and play at about 60 fps on the test machine (Ryzen 5 4500, RTX 3050). Known open issue: the game's
neural-network upscaler is stood in for by FSR 1 EASU.

**Ultrawide.** The F1 menu's *Ultrawide* setting (Screen tab, after a restart) renders 21:9 (2560 x 1080, 3440 x 1440
or 3840 x 1600) or 32:9 (3072 x 864 or 3840 x 1080) with the camera's view widened; the HUD keeps its 16:9 layout in the middle. Docked mode only. The F1 menu
is in English, Russian and Korean.

**Game versions.** Update 65536 is the only version SPR Recomp is developed and tested on. The setup also builds the base
game (1.0.0) and later updates, but that support is **experimental**: it is not certain that they build, start or play
correctly. The setup says so with a warning when it sees another version. Report problems on another version only after
checking them on update 65536.

| Phase | State |
| --- | --- |
| Dump intake | Extracted base and update ExeFS/RomFS are read in place; no keys needed. |
| Lifter | 259,913 functions in update 65536 across three modules; no unsupported instructions. |
| Horizon host | Boots through `nnMain`, the RomFS mount, HID, audio, saves and the character creator. |
| NVN 2 | Draws, passes, compute and presents work; a few procs (DLSS, dirty tile maps) are still missing. |
| Shaders | Eglantine lowers all 3,690 seed stages. |
| Gameplay | The first zone plays at about 60 fps, with the player's body. |

The detailed, current phase plan is [docs/raiders-plan.md](docs/raiders-plan.md). Shared architecture, build instructions,
and graphics notes are in [docs/architecture.md](docs/architecture.md), [docs/building.md](docs/building.md), and
[docs/maxwell.md](docs/maxwell.md). Bananza-specific notes remain in the `bananza-*` documents for reference.

## Game content boundary

This is a source-code fork; it does not include game files. Use your own legally obtained dump. Do not add game data,
keys, extracted assets, generated game code, or derived shader files to commits, issues, or pull requests. Local paths
belong in the ignored `config.local.toml`; generated and extracted files belong under ignored `build/` or `generated/`.
Instructions for obtaining game files are not provided.

## Requirements

- Windows 10 or 11, or Linux (SteamOS included) with glibc 2.34 or later, on an x86-64 CPU with AVX2 (a CPU
  with SSE4.2 but no AVX2 works too, more slowly: setup compiles the game for it). Linux is
  **experimental** (see [Linux](#linux)); macOS is not supported.
- A GPU with Vulkan 1.3 and a current driver. Tested on NVIDIA only; see [AMD graphics cards](#amd-graphics-cards).
- 16 GB of RAM plus a large page file (the process commits about 11 GB); 32 GB is comfortable.
- About 6 GB free for the build, besides the dump.
- Your own dump of *Splatoon Raiders* update 65536, as a `.nup` file or as extracted ExeFS and RomFS folders. No keys are
  needed.
- To build from source: the toolchain in [docs/building.md](docs/building.md) (MSYS2 UCRT64 Clang, Ninja, Visual
  Studio Build Tools, Python 3.12 and 3.14, the .NET SDK for the shader translator).

### AMD graphics cards

Whether SPR Recomp runs on AMD (Radeon) GPUs is **unknown**. Every test so far was on an NVIDIA RTX 3050, and the
maintainer has no machine with an AMD GPU to test on for now. The renderer only uses standard Vulkan, so it may work,
but the upstream projects saw AMD-specific problems (DKB Recomp had a device loss on AMD only), and some workarounds in
this code are tuned for NVIDIA's driver.

Version 0.1.8 has an **experimental** fix for AMD: a textured array the game never samples as a cube is no longer made
cube compatible, a combination AMD's Windows driver is known to sample wrongly (it matches the glitching sky texture
reported on a ROG Ally). Version 0.1.9 adds two more for AMD, from a report on an RX 9070 XT: the recorder thread is
off by default (it crashed at launch), and the compressed sky cube gets no block views (its sky and water came out
posterized). Version 0.2.0 adds three, from the logs of issues #2 and #14 and from mkw-recomp's AMD fixes: draws into
compressed textures AMD cannot render into go through an intermediate image instead of being dropped, the game
presents in relaxed FIFO where AMD's driver has no mailbox mode (a frame that misses the refresh no longer halves the
frame rate), and the recorder thread fences its commands before handing them over. All these fixes are
**experimental**: they were checked on NVIDIA only, so they are not a guarantee that every AMD problem is solved.

If you have an AMD card, a report is very welcome either way: open an
[issue](https://github.com/Elie-0066/SPR-Recomp-Project/issues) with your GPU, driver version, how far the game got
and the log (`logs\dkb.log`), even if everything works.

## Install

Download `SPR-Setup-<version>-windows.zip` from the [latest release](https://github.com/Elie-0066/SPR-Recomp-Project/releases/latest), unpack it into an empty
folder and run `SPR-Setup.exe`. It needs nothing else installed: the compiler, Python and the shader translator are in
the zip. The first install recompiles the whole game on your PC and takes about 30 minutes on a 6-core CPU (lifting,
then compiling about 280 MB of generated C, then preparing the shaders); later starts are immediate.

### Linux

Download `SPR-Setup-<version>-x86_64.AppImage` from the same release, make it executable and run it
(`chmod +x SPR-Setup-*.AppImage`, then `./SPR-Setup-*.AppImage`). It opens the same setup window and carries its own
compiler and Python, built against the Steam Runtime, so nothing needs installing, which matters on SteamOS's read-only
system. The finished install folder holds `spr-recomp`; start it with `./spr-recomp --boot`. The Linux package is
**experimental**: the runtime has been built and played from a checkout on Fedora with an AMD GPU, but the AppImage is
new and has not been played through yet. Reports, working or not, are welcome.

From a source checkout, the same setup runs with the repository's Python environment. It builds the game in one go from a `.nup` file or the extracted update folders, identifies the dump's version first
(warning when it is not the tested update 65536), and leaves a ready folder with `spr-recomp.exe` ([docs/installer.md](docs/installer.md)):

```powershell
.venv\Scripts\python.exe -m installer --game raiders --exefs <update-exefs> --romfs <complete-romfs> --dest <install-folder>
.venv\Scripts\python.exe -m installer.gui
```

## Build

The project uses the toolchain documented in [docs/building.md](docs/building.md): MSYS2 UCRT64 Clang and Ninja, plus
the repository's Python environments. With the Raiders update's ExeFS and RomFS directories already extracted:

```powershell
.venv\Scripts\python.exe recomp\gen.py --exefs <update-exefs> --out generated\raiders
.venv\Scripts\python.exe tools\build_game.py --version raiders --exefs <update-exefs> --romfs <update-romfs>
```

The build writes the executable and its derived index under `build\raiders`. Raiders' loose RomFS directory is indexed
in place, so it does not need to be repacked into a second multi-gigabyte image. Running it:

```powershell
build\raiders\spr-recomp.exe --boot
```

Running, settings and logs are covered in [docs/dkb-testing.md](docs/dkb-testing.md); controls in
[docs/controls.md](docs/controls.md).

## Reporting problems and contributing

Bugs go to the [issue tracker](https://github.com/Elie-0066/SPR-Recomp-Project/issues), with the template that fits: the commit you built, your GPU, driver and
Windows version, the log (`logs\dkb.log` next to `spr-recomp.exe`) and the steps to reproduce. Never attach game files,
keys, builds, shader caches or screenshots of the game. Issues about Raiders do not belong on the DKB Recomp or TotK
Recomp trackers.

Pull requests are welcome; read [CONTRIBUTING.md](CONTRIBUTING.md) first, and enable the content check before your first
commit:

```sh
git config core.hooksPath .githooks
```

Everyone taking part follows the [Code of Conduct](CODE_OF_CONDUCT.md).

## Credits

SPR Recomp stands on the work of [DKB Recomp](https://github.com/Lucas-blip-png/dkb-pc-recomp) and
[TotK Recomp](https://github.com/valentderah/totk-pc-recomp) and their contributors, whose commits and authors are kept
in this repository's history, and on the projects listed in [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md), among them
LAS Recomp, MacNativeGames, Eglantine (Eden), Ryujinx, Dear ImGui and SDL.

## Origins and licenses

This fork retains code from DKB Recomp and, through it, TotK Recomp. The relevant upstream attributions and terms are
in [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md). The repository as a whole is GPL-3.0-or-later because it includes
Eglantine's GPL shader lowering ([LICENSE](LICENSE)); files originating in TotK Recomp retain their MIT terms
([LICENSE-MIT](LICENSE-MIT)). Third-party code keeps its own license. The game and its trademarks are not licensed by
this repository. This is an independent, non-commercial fan project and is not affiliated with or endorsed by
Nintendo.
