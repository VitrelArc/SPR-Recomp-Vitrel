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

Everything below is on top of upstream 0.3.1 and experimental. A fresh Splatoon Raiders setup now runs with automatic
game speed correction at your monitor's refresh rate (`raiders_tick = auto`, `fps_limit = display`) and frame
generation off by default; any values already saved in `dkb.ini` stay. Every setting can be changed in the F1 menu, in
`dkb.ini` (`key = value`), or in the environment as `TOTK_` plus the key in capitals (`TOTK_FPS_LIMIT=60`).

There are no builds to download here. Build it from source ([docs/building.md](docs/building.md)), or take the commits
you want: each change is a commit of its own on top of upstream, and its message says what it does and what is still
known to go wrong.

**Choose the files of update 1.1.0 (65536) when you build.** The setup window has no field of its own for the update:

- **ExeFS folder:** the ExeFS of the update, not of the base game.
- **RomFS folder:** the complete RomFS, which is the base game's with the update's laid over it.

A build from the base game (1.0.0) has no frame rate limit, no game speed correction and no direct mouse camera. If you
already have one, run the setup again with the same install folder and the update's two folders. Your save and settings
stay.

**Newest changes** (by commit title)

| Commit | What it does | Check |
| --- | --- | --- |
| *Three more gameplay cheats: Showstopper, tank ability and enemy damage* | Showstopper always ready, an endless tank ability, and 1.5x to 10x damage to enemies, which the damage numbers show too. Off by default. | raid and target range runs with each one off and on |
| *God mode also covers falls into water and off the map* | With god mode on, a fall no longer costs health or a life. | falls in raid runs, off and on |

<details>
<summary><b>Earlier changes</b> (click to open)</summary>

Upscalers and the first cheats:

| Commit | What it does |
| --- | --- |
| *Upscale the 3D of Splatoon Raiders with FSR 3, FSR 4 or DLSS, in five quality modes* | A sharper picture from a smaller 3D size, or smoother edges at full size. FSR 1 stays the default. **DLSS has not run on an NVIDIA card yet.** |
| *Fetch AMD's and NVIDIA's files for FSR and DLSS from their makers, from the menu* | Two optional buttons under F1 > Advanced. Nothing is downloaded before you accept it. |
| *Three gameplay cheats for Splatoon Raiders: god mode, infinite ink and no cooldowns* | Three switches under F1 > Mods/Cheats, off by default. |

HDR and the Mods/Cheats tab:

| Commit | What it does |
| --- | --- |
| *HDR for Splatoon Raiders: the game's own HDR picture, switchable while playing* | The game draws its own HDR picture, as on the console, instead of a stretched SDR one. The start screen is no longer green with HDR on. |
| *Add a Mods/Cheats tab to the menu, with an ink color of your own as the first entry* | Play with any ink color you like, chosen on a color wheel. Off by default. |
| *The in-game menu no longer ends the game when a key follows the controller's X button* | Pressing X on the controller in the open F1 menu and then a key, for example Alt+Tab, could end the game. |

For handhelds such as the Steam Deck:

| Commit | What it does |
| --- | --- |
| *Copy only the painted parts of the mission ink map* | In raids every ink splat copied the whole ink map. Now only the painted 1% of it is copied. `TOTK_FEEDBACK_SNAP_AREA=0` is the old way. |
| *Overlap game steps with the graphics work below 60 fps, as a setting for handhelds* | `logic_overlap = 1`: the game no longer waits for the graphics chip below 60 fps. Linux only. |
| *Make the lookups of a draw cheaper on the replaying thread* | A little less processor work for everything that is drawn. |
| *Make the graphics commands on a thread of their own on the Steam Deck, as a setting* | `vk_recorder = 1`: a second thread for the graphics driver's work. |
| *Keep the processor clock high on handhelds, as a setting that is off by default* | `clock_hold = 1`: a few more frames in calm places for a lot more battery. Linux only. |

Setup and game version:

| Commit | What it does |
| --- | --- |
| *Say in the Raiders setup which game version to choose and which one was found* | The setup window says that its folders must come from the update, and warns about the base game. |
| *Keep the Raiders frame rate limit in the menu when the game version has none* | The row is greyed out and names the update it needs, instead of missing. |

Frame generation and raid speed:

| Commit | What it does |
| --- | --- |
| *Let AMD's FSR 3 and FSR 4 make the generated frames, as two more choices of frame generation* (with the two commits before it) | FSR 3 and FSR 4 frame generation, with the game's HUD kept sharp. |
| *Give FSR frame generation the motion of single objects, with a setting* (with the commit before it) | FSR also follows characters, weapons and other solid things, which could show double in the made frames. |
| *Keep making frames above half the refresh rate when presents do not wait* | With `vk_present = immediate`, frame generation no longer pauses above 189 fps at 360 Hz, but above 378. |
| *Give frame generation and upscaling a tab of their own in the menu* | F1 > Frame gen & upscaling. |
| *Read a submission's occlusion counts with one driver call instead of two per report* and *Quadruple the occlusion query ring: a busy raid filled it* | Busy raid floors are faster (about 76 to 99 fps in a scripted Floor 3 fight), and no ink is left out of the counts. |
| *Say in the full overlay when frame generation is on but paused* | "Frame gen paused: above N fps". |

Fixes:

| Commit | What it does |
| --- | --- |
| *Keep signed zeros in fragment shaders on AMD's own drivers* | No more white streaks on the distant sea on AMD. `TOTK_SIGNED_ZERO=0` is the old way. |
| *Do not copy the raid fog's mesh before every draw on AMD* | Floor 3 of Chowda Buried Ruins went from about 40 to 81 fps in the same fight on AMD. `TOTK_VERTEX_NARROW=0` is the old way. |
| *Batch deferred uniform buffer writes at existing pass breaks* | Thousands of small copies a frame go out as one. **This is haoccy0u's work**, [upstream pull request 81](https://github.com/Elie-0066/SPR-Recomp-Project/pull/81), unchanged. `TOTK_UB_BATCH=0` is the old way. |
| *Take no GPU counter query on a Raiders step whose commands are dropped* | Squid form below 60 fps no longer stays slow on ink or fast off it. |
| *Keep the address range of MapSharedMemory taken* | A rare random crash (about 1 run in 80), not specific to this fork. |

The remaining small commits add tests, names in the performance trace and corrected notes.

</details>

**What this fork adds**

- **Normal game speed below 60 fps** (`raiders_tick = auto`, on by default; F1 > Advanced > Testing). The game slows
  down when it drops under 60 fps. This runs the game's own logic step up to 4 times per shown frame so it keeps 60
  updates a second, while isolated or paired loading stalls (>= 50 ms) resume with a single step instead of bursting.
  `off`, `once`, and `2`-`4` are available for testing.
- **Frame rates above 60 and live F1 > Screen controls** (`fps_limit = 30..360 | display | unlimited`, default
  `display`, live). Frames without a logic step redraw the current state so game speed stays 60 updates a second; set
  Frame rate limit to `60 FPS` (or Game speed correction to `Off` and restart) to restore original 60 Hz pacing. This and
  the game speed correction need a build from update 65536.
- **Frame generation, with a choice of three** (`frame_gen = 2x`, `fsr3` or `fsr4`, off by default, live in F1 > Frame
  gen & upscaling). `2x` is the built-in one and needs nothing else. FSR 3 and FSR 4 need files of AMD's, which are
  not part of this project: download them from the menu (see below) or put them in place by hand
  ([docs/dkb-framegen.md](docs/dkb-framegen.md)). FSR 4 needs a Radeon RX 9000 card. Where something is missing, the next
  simpler one is used.
- **Upscalers for the 3D** (`raiders_upscaler = fsr1`, `fsr3`, `fsr4` or `dlss`, default `fsr1`, live in F1 > Frame gen &
  upscaling). The game draws its 3D smaller than the picture. FSR 3, FSR 4 and DLSS enlarge it with the detail of several
  frames, FSR 1 stretches one. FSR 4 needs a Radeon RX 9000 card, DLSS a GeForce RTX. FSR 1 runs where something is missing.
  They work in HDR and together with frame generation ([docs/raiders-upscaling.md](docs/raiders-upscaling.md)).
- **3D quality modes** (`raiders_3d`): Native AA (`full`, 100%), Quality (`game`, 67%, the default), Balanced (59%),
  Performance (50%) and, at 2160p, Ultra Performance (33%). They change live, only Native AA needs a restart. The menu now
  lists resolution, 3D quality, 3D upscaler and window scaling in the order the picture is made.
- **AMD's and NVIDIA's files from the menu** (F1 > Advanced > Files for FSR and DLSS, Windows only). One button for each
  maker, both optional. The files come from the maker's own GitHub page and are checked before they are used.
- **Object motion for FSR** (`object_motion`, on by itself with FSR 3 or FSR 4 unless you turn it off). It makes the made
  frames more accurate where things move by themselves.
- **Frame generation with normal vsync, so it works on AMD.** It used to make no frames without mailbox present mode,
  which AMD's driver does not have. Under FIFO it works when the display's refresh is at least 2.1 times the game's frame
  rate: 126 Hz for 60 fps, 252 Hz for 120 fps.
- **The game's own HDR picture** (`hdr = 1`, off by default, live in F1 > Screen; needs HDR on in Windows). Brightness follows
  your display and the SDR brightness set in Windows until you set `hdr_peak_nits`, `hdr_game_nits` and `hdr_ui_nits`
  yourself. Frame generation and the color settings work with it. `hdr_native = 0` is the old way.
- **An ink color of your own** (F1 > Mods/Cheats, live, off by default: `ink_override = 1` and `ink_color = RRGGBB`). It
  changes your ink, tank, hair, weapon and HUD, not the enemies' ink and not your save. `ink_accents_match` keeps the hue of
  glows and of the bow's dots, which the game shifts. `ink_floor_match` keeps ink on the ground close to the color you chose,
  where the game makes darker colors almost black in the sun. Needs a build from update 65536.
- **Gameplay cheats** (F1 > Mods/Cheats, live, off by default): `cheat_god` (no damage, and falls cost nothing),
  `cheat_inf_ink` (shots and dodges cost no ink), `cheat_no_cd` (no cooldown on gadgets and the tank ability),
  `cheat_full_special` (Showstopper always ready), `cheat_inf_style` (a tank ability that has started keeps going) and
  `cheat_enemy_dmg` with `cheat_enemy_dmg_mult` (1.5x to 10x damage to enemies and bosses, also in the damage numbers). They
  do not touch allies or your save. Needs a build from update 65536.
- **Settings for handhelds** (F1 > Advanced > Scheduling): `logic_overlap` and `vk_recorder`, both on by themselves on a
  Steam Deck, and `clock_hold`, off everywhere. Each row only shows where it can work.
- **The performance overlay shows both rates** with frame generation on, e.g. `120 fps · 240 shown`, and now reports
  the active Raiders frame limit instead of a hardcoded 60.
- **Hardened command lifetime, clocks, and catch-up sync.** NVN command recordings stay pinned through replay; the world
  clock, `fps:` reporting, and Raiders mouse-camera timeout follow the fixed tick; automatic catch-up waits on the prior
  present before running a second calc so catch-up frames do not overwrite the prior frame's uniform ring data; and a
  redrawn frame skips a re-recorded command list instead of crashing (with fuller crash logs elsewhere).

**Tested** on update 65536, on the hardware listed at the top: one 18-minute session at native 1440p
(`raiders_res = 1440p`, `raiders_3d = full`, `smaa = high`) with `frame_gen = fsr4`, object motion on, `fps_limit =
unlimited` and `vk_present = immediate` on a 360 Hz display. It ran on the code from before the changes for handhelds, HDR,
the Mods/Cheats tab and the upscalers.

Those later changes were played in several sessions on this PC, on development builds with some debugging tools that are not
published here. The two longest, 51 and 48 minutes, ended with a clean exit and no errors. In the 48 minutes, with HDR, Native
AA with FSR 4 and FSR 4 frame generation, 3D scenes ran at 141 real and 283 shown fps (median of 13 minutes). The smaller
quality modes were only used in scripted runs. The table is from the 18-minute session:

| Measured | Result |
| --- | --- |
| Real frame rate in 3D scenes (14.8 minutes, without menus and loading) | 156 fps median, 157 average, mostly between 129 and 194 |
| Shown frame rate there, with the made frames | 313 fps median, 313 average |
| Heaviest minute | 136 real fps average (126 to 144), about 272 shown |
| Game speed | 60.0 updates a second median; it fell below 58 only for moments around loading |
| Pauses over 50 ms | in short bursts around loading (longest 365 ms), and one of 57 ms in the middle of play, see the known issues |
| Stability | clean exit, no errors in the log |

The figures come from the game's own log, in steps of 5 seconds.

**What the upscalers cost and the modes gain**, real frame rate in scripted runs, one run each:

| Scene | Result |
| --- | --- |
| Floor 3 fight, 1440p, Quality | FSR 1 about 98 fps, FSR 3 92, FSR 4 87 |
| Floor 3 fight, FSR 4, Quality and Performance | 1440p 85 and 87 fps, 2160p 69 and 70: here the processor is the limit |
| Base camp, 2160p, FSR 4 | Native AA 89 fps, Quality 94, Performance 107, Ultra Performance 115 |

**Steam Deck**, real frame rate without frame generation. Measured on one Steam Deck OLED at its normal 15 W, on
1280x800, with scripted runs and no frame rate limit:

| Place | Before the changes for handhelds | Now | With `clock_hold = 1` |
| --- | --- | --- | --- |
| Base camp, standing still | about 23 fps | 33 to 35 fps | about 38 fps, for 13.5 W instead of 7 to 8 W |
| Fight on Floor 3 of a raid | about 9 to 10 fps | about 32 fps | no gain |

A fight is never the same twice, and single runs were between 26 and 33 fps. The built-in 2x frame generation about doubles
what is shown. With it, a limit of 40 fps and watch recording on, the same fight ran at 26 to 32 real fps. In a real
26-minute session before these changes the median was 26 fps. The newer version has been played there too and runs better,
but normal play was not measured again yet.

**About these numbers**

Most of the PC performance comes from the machine it was measured on (Ryzen 9 9950X3D, RX 9070 XT, 32 GB DDR5), which is much
faster than most. Treat the frame rates as fairly arbitrary for any other PC: they show how this build ran on that one
machine, not what to expect on yours. Slower hardware will get lower numbers.

Known issues:
- Slight loading-screen flicker. The stall guard and the catch-up present sync reduced it a lot and none was reported from
  the session above, but it can still show now and then on the large loading screen. Unknown if it is related to frame
  generation or 1440p rendering.
- Busy raid floors are still the heaviest part of the game: about 99 fps in a scripted Floor 3 fight without frame
  generation. The CPU side of the renderer is most of what is left.
- One pause of 145 ms in the middle of an earlier 32-minute session waited for the graphics card. The two sessions before it and
  the one after it had none like it, and its cause is unknown.
- Object motion can cause one short stutter (35 to 50 ms) the first time a new kind of mesh comes into view.
- With no frame rate limit, frame generation pauses whenever the game runs too fast for it, and goes on again below that:
  above about 171 fps at 360 Hz with vsync, and above 378 with `vk_present = immediate`, where the picture can tear.
- HDR was only checked with one HDR10 monitor on an RX 9070 XT, on Windows. FSR 1 upscaling and SMAA are off in it. The first
  switch to it after a start can show two frames without the 3D scene. With FSR 4, each switch between SDR and HDR can keep
  another 600 MB of graphics memory until the game is closed.
- Own ink color: the game's own artwork, such as the weapon pictures on the gear screen, keeps its colors. The glow in the
  bow's ring can have another tone than the ink. With `ink_floor_match`, ink in darker raids is still a little brighter than the
  color you chose. Above about 90% brightness ink on the ground glares.
- DLSS has only been tested against a stand-in for NVIDIA's code, and NVIDIA's download button not on an NVIDIA PC.
- The 3D upscalers were only tested on Windows and an RX 9070 XT, not with ultrawide. One takes about 550 MB of graphics
  memory at 1440p, which FSR 4 keeps until the game is closed.
- Cheats: mostly tested in scripted runs, with few weapons and gadgets. The tank ability was only started by a test, not with a
  tank that has one. Not tested: dodges with infinite ink, bosses with more damage, and 3x and 10x. At 1.5x the damage shown
  can differ by 1 from the health lost. "Danger!" flashes briefly when god mode saves you from a fall.
- Rarely (2 of about 100 scripted raid runs) the litter and marks on a raid floor are solid black for a whole stage. The cause
  is unknown.
- FSR: effects, ink shots and splashes, water and swaying plants have no motion of their own to give, so they can smear or
  show double in the made frames, and smear with the upscalers, most of all with FSR 3.
- FSR 4 takes 10 to 14 seconds to set up the first time (the built-in 2x runs meanwhile) and keeps about 600 MB of graphics
  memory until the game is closed. FSR 3 uses about 1.7 GB while it is on. Both are Windows only and were only tested on an
  RX 9070 XT.
- The raid, sea and crash fixes were only compared before and after on one AMD card (RX 9070 XT) and on Windows.
- Steam Deck: only tested on one Steam Deck OLED, with one camp and one raid, almost only in scripted runs. It is still
  well below 60 fps and mostly below the 40 fps limit it starts with. The built-in 2x is the only frame generation there.
- `vk_recorder = 1` on a PC with an AMD card is untested here. It is the setting that once crashed at launch.
- Game versions other than update 65536 have no frame rate limit and no game speed correction. For a `.nup` file, the setup
  names the version only after Start, and installing from one was not tested with the latest setup.
- Audio crackling/static has been heard in earlier long uncapped sessions with the tick on.
- Forced 2-step test mode (`raiders_tick = 2`) skips the early present wait because it hung at boot (`procFrame 17`,
  cause open); automatic catch-up and other modes are unaffected.
- The built-in 2x also interpolates the game's own UI, so the HUD can ghost there. Fast motion can smear with all three, and
  none makes more than one frame between two of the game's.
- Above about 190 fps the CPU side of the renderer (NVN-to-Vulkan replay) is the limit.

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
