# SPR Recomp

This is a fork of the main repo that I keep up to date with new upstream versions. It carries my own changes, all made with Claude. I'm not a dev, so I don't and can't review them myself. It's on you (or your clanker) to review them.

Consider that your warning and AI slop disclaimer.

## The changes here work slightly, or maybe work. There are no releases, because the repo and its changes are not in a releasable or playable state.

This is merely a repo I upload my changes to so I don't lose data. You are free to use them in your own fork. All of these changes need way more testing before I will confidently say they work. 

I currently test with:

- Windows 11
- RX 9070 XT
- Ryzen 9 9950X3D
- 32 GB DDR5
- 2560x1440 native rendering scale
- FSR 4 as anti-aliasing at native resolution (no upscaling)
- Frame generation on, now with AMD's FSR 4 (before that, the built-in Lossless Scaling type)
- Uncapped frame rate

FSR frame generation and the FSR upscalers are in. DLSS upscaling is in but not tested on an Nvidia card yet. XeSS and DLSS frame generation are planned.

Almost all of my testing is on AMD. I have only just started trying an Nvidia PC, so I still have no idea how well these changes run there.

I try to test thoroughly, with 30+ minute sessions that cover stage loading, movement, graphical comparisons and combat in most level types. There are still issues, mostly slight graphical ones. The time I did spend playing was pretty stable, with one or two full crashes.

Claude's summary of our changes.

Everything below is on top of upstream 0.6.0 and experimental. This page only lists what this fork adds or does differently.
Much of my earlier work is part of upstream by now: the multiplayer, the fixes for the sea and the raid fog on AMD, and
several speed and crash fixes. This fork also carries newer multiplayer improvements (clearer room steps, removing players
over Steam and Epic, logs that are safe to share, and updated [multiplayer guides](docs/multiplayer.md)) and a built-in
Save Manager.

There are no builds to download here. Build it from source ([docs/building.md](docs/building.md)) with the files of
**update 1.1.0 (65536)**, not of the base game: the ExeFS of the update, and the complete RomFS with the update's files over
the base game's. Without the update there is no frame rate limit, no game speed correction, no cheats and no direct mouse
camera.

Every setting is in the F1 menu and in `spr.ini` (`key = value`). An existing `dkb.ini` is copied to it at the first start.

**What this fork adds**

| What | Where | Default |
| --- | --- | --- |
| **Frame rates above 60** without made frames, 30 to 360 fps, your display's rate or no limit | `fps_limit` | `display` |
| **Normal game speed below 60 fps**: the game's logic keeps 60 updates a second | `raiders_tick` | `auto` |
| **Frame generation** with the built-in 2x, or AMD's FSR 3 or FSR 4. FSR also follows single objects (`object_motion`) | `frame_gen` | off |
| **Upscalers for the 3D**: FSR 3, FSR 4 and DLSS gather detail from several frames. FSR 3 is built in, is told where ink and effects move on their own, and fixes black ink splashes in affected camera views | `raiders_upscaler` | FSR 1 |
| **3D quality modes**: Native AA, Quality, Balanced, Performance and, at 2160p, Ultra Performance | `raiders_3d` | Quality |
| **The game's own HDR picture**, also with frame generation and the upscalers | `hdr` | off |
| **Save manager**: multiple save slots (create, rename, duplicate, delete, safe switch on restart), manual and automatic backup restore, and save folder import/export ([guide](docs/save-manager.md)) | F1 > Game | active save as `Main` |
| **Multiplayer improvements**: clearer room messages and ZR leave notice, removing players over Steam and Epic (pipe v3; rebuild both helpers), **Make logs to share** (`--clean-logs`), and updated guides with menu pictures | F1 > Network / Advanced | on by itself |
| **AMD's and NVIDIA's files from the menu**: optional, only after you accept the download, checked before use | F1 > Advanced | not there |
| **An ink color of your own** | F1 > Mods/Cheats | off |
| **Gameplay cheats**: no damage, infinite ink, no cooldowns, Showstopper always ready, endless tank ability, 1.5x to 10x damage | F1 > Mods/Cheats | off |
| **Settings for handhelds** such as the Steam Deck: `logic_overlap`, `vk_recorder` and `clock_hold` | F1 > Advanced | the first two on a Steam Deck |
| **Less processor work in the renderer**, most of all in raids | on by itself | |
| **A fix for wrong pictures on older AMD cards**, and one for static in the sound | on by itself | |

FSR 4 needs Windows, AMD's files and a Radeon that supports it, DLSS needs Windows, NVIDIA's file and a GeForce RTX. When
something is missing, the next simpler choice runs. More: [save manager](docs/save-manager.md), [upscalers](docs/raiders-upscaling.md),
[frame generation](docs/dkb-framegen.md), [all settings](docs/dkb-testing.md).

**Left out on purpose:** upstream's search for updates and its updater, which would install the original over this version,
and its frame generation up to 240 fps, because this fork has its own.

<details>
<summary><b>Tests and measurements</b> (click to open)</summary>

These figures are from versions before 0.6.0 was merged, on the hardware listed at the top. They show how the game ran on that
one machine, which is much faster than most, not what to expect on yours.

| Measured | Result |
| --- | --- |
| 18 minutes of play, 1440p, Native AA, FSR 4 frame generation, no limit | 156 real and 313 shown fps (median in 3D scenes), 60.0 game updates a second |
| 48 minutes of play with HDR, FSR 4 as anti-aliasing and FSR 4 frame generation | 141 real and 283 shown fps (median in 3D scenes) |
| Floor 3 raid fight, 1440p, Quality | FSR 1 about 98 fps, FSR 3 92, FSR 4 87 |
| Base camp, 2160p, FSR 4 | Native AA 89 fps, Quality 94, Performance 107, Ultra Performance 115 |
| Steam Deck OLED, 1280x800, camp, without frame generation | 33 to 35 fps, about 23 before the changes for handhelds |
| Steam Deck OLED, 1280x800, Floor 3 raid fight, without frame generation | about 32 fps, about 9 to 10 before |

</details>

<details>
<summary><b>Known issues</b> (click to open)</summary>

- **DLSS has not run on an NVIDIA card yet**, only against a stand-in for NVIDIA's code. NVIDIA's download button was not
  tried on an NVIDIA PC either.
- The built-in FSR 3 has not run on Linux or the Steam Deck yet. The upscalers were only tested on an RX 9070 XT, and not
  with ultrawide.
- Effects, ink splashes, water and swaying plants can smear or show double with the upscalers and in the made frames. The
  built-in 2x also changes the HUD, so that can ghost.
- FSR 4 takes 10 to 14 seconds to set up the first time and keeps about 600 MB of graphics memory until the game is closed.
- Frame generation pauses while the game is too fast for the display: at 360 Hz above about 171 fps with vsync, above 378 with
  `vk_present = immediate`.
- Loading screens can flicker a little. Object motion can cause one short stutter when a new kind of mesh comes into view.
- HDR was only checked with one HDR10 monitor, on Windows. FSR 1 and SMAA are off in it.
- Own ink color: pictures of weapons keep the game's colors, and very bright colors glare on the ground.
- Cheats were mostly tested in scripted runs with few weapons. 3x and 10x damage and bosses were not tested.
- Rarely the litter on a raid floor is solid black for a whole stage. The cause is unknown.
- The Steam Deck stays below 40 real fps in most places.
- `vk_recorder = 1` crashed at launch on a PC with an AMD card in the past and is off there.
- Removing a player over Steam and Epic has only been tested with stand-ins, not with real accounts yet. Steam cannot throw a player out of its own lobby, so the host's helper stops talking to them instead. Both helpers must be rebuilt for pipe version 3.
- Save manager: switching slots, restoring a backup, or replacing the active save applies on restart (with an automatic safety backup first). Core slot/backup/import/export logic passed offline unit tests; full in-game testing is still early.
- The menu texts of this fork's own settings are only partly translated in the languages that came with 0.6.0.

</details>

<a href="https://recomplauncher.com/game/spr-recomp-project"><picture><source media="(prefers-color-scheme: dark)" srcset="https://recomplauncher.com/assets/press/launcher/badge-light.svg"><img alt="Get it on RecompLauncher" src="https://recomplauncher.com/assets/press/launcher/badge-dark.svg" height="48"></picture></a>

## Don't forget to follow the original dev on Twitter for updates on future releases: https://x.com/Lyriiiie

Don't join the Discord about problems with my build. Join only if you are running the original, or want to speak to others about the recomp in general.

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

**[Download the latest release of the original](https://github.com/Elie-0066/SPR-Recomp-Project/releases/latest)** (Windows zip and Linux AppImage, no game data). **Early, playable in parts.** The title, the opening cutscene, the character creator, the hub and the first gameplay
zone render and play at about 60 fps on the test machine (Ryzen 5 4500, RTX 3050). Known open issue: the game's
neural-network upscaler is stood in for by FSR 1 EASU.

**Ultrawide.** The F1 menu's *Ultrawide* setting (Screen tab, after a restart) renders 21:9 (2560 x 1080, 3440 x 1440
or 3840 x 1600) or 32:9 (3072 x 864 or 3840 x 1080) with the camera's view widened; the HUD keeps its 16:9 layout in the middle. Docked mode only. The F1 menu
is in English, French, German, Spanish, Italian, Brazilian Portuguese, Russian, Japanese, Korean and Simplified Chinese.

**The camera slides by itself.** That is the drift of your controller's gyro. Keep the controller still, in the hand or on a
table, and choose **Calibrate gyro** in the F1 menu's Controls tab; the result is kept for the next start
([docs/controls.md](docs/controls.md)).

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
- A GPU with Vulkan 1.3 and a current driver. The maintainer tests on NVIDIA only; see [AMD graphics cards](#amd-graphics-cards).
- 16 GB of RAM plus a large page file (the process commits about 11 GB); 32 GB is comfortable.
- About 6 GB free for the build, besides the dump.
- Your own dump of *Splatoon Raiders* update 65536, as a `.nup` file or as extracted ExeFS and RomFS folders. No keys are
  needed.
- To build from source: the toolchain in [docs/building.md](docs/building.md) (MSYS2 UCRT64 Clang, Ninja, Visual
  Studio Build Tools, Python 3.12 and 3.14, the .NET SDK for the shader translator).

### AMD graphics cards

SPR Recomp runs on some AMD (Radeon) GPUs and has open problems on others. The maintainer tests on an NVIDIA RTX 3050 and
has no machine with an AMD GPU for now, so what is known about AMD comes from players and forks. The renderer only uses standard Vulkan,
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

Version 0.4.0 takes two more from [VitrelArc's fork](https://github.com/VitrelArc/SPR-Recomp-Vitrel), which is played on
an RX 9070 XT: no more white streaks on the distant sea, and much faster fog in raids. Still open: a green picture on
RX 580 cards (issue #65), black blocks on an RX 6650 XT (issue #77) and crashes (issues #28, #56, #64 and #80).

If you have an AMD card, a report is very welcome either way: open an
[issue](https://github.com/Elie-0066/SPR-Recomp-Project/issues) with your GPU, driver version, how far the game got
and the log (**F1 > Advanced > Make logs to share**), even if everything works.

## Install

These are the original project's packages. They do not contain the changes of this fork.

Download `SPR-Setup-<version>-windows.zip` from the [latest release](https://github.com/Elie-0066/SPR-Recomp-Project/releases/latest), unpack it into an empty
folder and run `SPR-Setup.exe`. It needs nothing else installed: the compiler, Python and the shader translator are in
the zip. The first install recompiles the whole game on your PC and takes about 30 minutes on a 6-core CPU (lifting,
then compiling about 280 MB of generated C, then preparing the shaders); later starts are immediate.

### Update

The update from inside the game is not part of this fork. To move to a newer version of it, build again from the newer source.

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

## Multiplayer

Up to four players can raid together. At the radio in camp, **Local Play** plays in the home network, and **Online Play** uses Steam, Epic Online Services or a direct connection to the host, chosen in F1 > Network. The game never connects to Nintendo's servers. Valve's and Epic's files are not included, the guide says how each player adds them.

Everything about it, step by step: [docs/multiplayer.md](docs/multiplayer.md). Only play with people you trust.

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
Windows version, the log (**F1 > Advanced > Make logs to share**, which takes IP addresses and your user name out) and the steps to reproduce. Never attach game files,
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
