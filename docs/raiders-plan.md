# SPR Recomp (Splatoon Raiders) — plan

This repository is a fork of [DKB Recomp](https://github.com/Lucas-blip-png/dkb-pc-recomp), retargeted from *Donkey
Kong Bananza* to *Splatoon Raiders* (Nintendo Switch 2). DKB Recomp is itself built on
[TotK Recomp](https://github.com/valentderah/totk-pc-recomp). No emulator runs at play time: the game's ARM64 code
is lifted to C ahead of time, compiled with Clang, and its NVN 2 graphics calls are answered by a host implementation
that renders through Vulkan.

The lifter, Horizon host, and Vulkan backend are largely retained from DKB Recomp and its upstream projects. No game
files are in this repository and none will be. The build reads the user's own dump from
`config.local.toml`; everything derived from it stays under `build/` and `generated/` (both git-ignored).

## Dump

| Item | Value |
|---|---|
| Dump root | the folder named in `config.local.toml` (ignored) |
| ExeFS | `base\exefs` (`main`, `sdk`, `subsdk0`, `rtld`, `main.npdm`) |
| RomFS | `base\romfs`, 46,339 files, 12.7 GiB |
| Update | `updates\65536` (complete ExeFS, incremental RomFS overlay) |
| Program id | `0x0400380020056000` (ACI0 at `main.npdm`+0x560) |
| Module name | `Spiral` (in `main`, at the end of the NSO header) |
| Executable | NSO0, flags `0x7F`: text/rodata/data LZ4-compressed, hashes valid, execute-only, no ZBIC |
| Imports | `main`: 1,270 (needs `movie.nss`, `nnSdk.nss`); `subsdk0`: 257; `sdk`: 8 |

The base and the update share the same layout; the update's `main` is 4,801 bytes larger and its text is 0x16C0 bytes
larger. The first target is the update (`v65536`), because it is the version users have installed; base 1.0.0 stays as
a fallback if a regression has to be bisected.

Other versions are experimental. The installer accepts the base (`tools/data/expected-raiders-base.json`) and any later
update of the game with the warning `warn.spr_version_experimental`; none of them has been lifted, built or run. The
runtime showed no address tied to 65536 in a search (its Raiders paths key on `rt_game_target` and on shader hashes), so the risks are
lifter gaps in code the update does not have, and SDK or NVN 2 calls a later update adds.

## Engine notes

- Nintendo EPD's engine of the Splatoon family: RomFS top level `Phive`, `Gyml`, `AS`, `Banc`, `Mals`, `Logic`,
  `RSDB`, `SLink2`, `ELink2`, plus `Shader`, `Sound`, `UI`, `Model`, `Tex`, `Effect`, `Pack`.
- Graphics is NVN 2 (`Nin_Ounce_NVN2` in asset names). `main` imports only `nvnBootstrapLoader` and `nvnPrivate0`:
  the function table is fetched at run time, exactly as in DKB Recomp, so the whole NVN 2 surface is intercepted at
  one place.
- Shaders are precompiled in the RomFS: the update contains `Shader\Hoian_UBER.Product.110.product.Nin_Ounce_NVN2.bfsha.zs`
  and `Shader\Sample.Nin_Ounce_NVN2.release.sarc.zs`. The census reads the loose base RomFS plus the update overlay,
  decompresses zstd frames, walks SARC members and extracts short-control NVN 2 stages embedded in FSHA/BNSH.
  It found 3,690 unique stages and wrote the ignored `build\raiders\shaders\seed-nvn2.bin` pack, also copied to
  `build\raiders\seed-nvn2.bin` where the runtime expects it. The xlate translator runs through a local .NET-host
  launcher. Runtime lowering accepts 3,660 stages; 30 still fail Eglantine lowering (29 byte-to-float modes and one
  multiply-wide addend mode). Driver-cache preparation completed 4,940 of 4,940 Vulkan stage variants with no failures.
- `main` imports `movie.nss`; the sdk module exports the `nn::movie` classes. The host needs the codec surface
  DKB implemented for VP9 (`runtime/ov_codec.c`, libvpx).

## Host surface

Measured from the ExeFS export/import tables (the loader resolves imports by name, so this is the whole host contract):

- `main` imports 1,270 symbols. 1,256 are exports of the lifted `sdk` (`nnSdk.nss`) and `subsdk0` (`movie.nss`), so
  they stay guest code: `nn::os`, `nn::fs`, `nn::oe`, `nn::am`, `nn::codec`, the C++ ABI and libc all arrive as
  lifted ARM64. The remaining 14 are **weak**, so the loader binds them to 0 as the console does when the optional
  library is absent: zstd's tracing hooks from `nn::pia` (`ZSTD_trace_{compress,decompress}_{begin,end}`), two gRPC
  thread-local guards (`_ZTHN9grpc_core...`) and Nintendo's runtime shader compiler (`glslcCompile*`, `glslcInitialize`,
  `glslcSetAllocator`, `glslcGetVersion`, `glslcFinalize`, ...). They need no host implementation, only a log line if
  one is ever called.
- `sdk` imports 8 symbols: `malloc`, `free`, `calloc`, `realloc`, `aligned_alloc` and
  `__nnDetailNintendoSdkRuntimeObjectFile`, all defined by `main` (its own musl), plus `nnMain` and `nninitStartup`,
  which `main` exports for `sdk` to call back into. `subsdk0` imports 257, all defined by `sdk` and `main`.
- `main.npdm` asks for priority 44, core 0 and a 1 MiB stack, the values `runtime/boot.c` `check_npdm` already
  requires. `main` exports nothing named `nn::init::Start`; `sdk` does (`_ZN2nn4init5StartEmmPFvvES2_S2_`), which is
  the entry point `runtime/boot.c` calls.

So the first boot needs no new host function at all: what the port must supply is the SVC layer (`runtime/svc.c`,
`kernel.c`, `memory.c`) and whatever the guest `nnSdk` asks the kernel for.

## Status

| Phase | | State |
|---|---|---|
| P0 Dump intake | ✅ | Loose ExeFS/RomFS read in place; no keys needed. NSO0 header parsed; module name and build ids read. |
| P1 Lifter | ✅ | Update 65536 lifted with **0 unsupported instructions**: `main` 212,406, `sdk` 45,972, `subsdk0` 1,535. 1,107 MB + 151 MB + 9 MB of C. Generated modules must match the ExeFS loaded by the runtime; segment boundaries differ between base and update. |
| P2 Horizon host | ✅ | Boots through `nnMain`, the RomFS mount, HID, audio, saves and the character creator. `nn::nfp` (amiibo) and `nn::ngc::ProfanityFilter` (name check) are answered by `runtime/ov_system.c`; without them the game opens services the host lacks (`nfp:user`, `ngc:u`) and `sm` is fatal. |
| P3 NVN 2 front end | partial | Draws, passes, compute and presents work. Missing procs are still listed in the log (DLSS, dirty tile map, cooperative vectors). |
| P4 Shaders | ✅ | Eglantine lowers all 3,690 seed stages of `seed-nvn2.bin` (an offline run of `LowerToMaxwell` over the pack reported 0 failures). The last fixes: nested `CALL` linkage (the Maxwell front end inlines `CAL`) and `IMAD Rd, RZ, RZ, -c[..]` lowered as `MOV` from the constant buffer plus a negating `IADD` (`lower_to_maxwell.h`, cases 0x944 and 0x424/0x624). A failed lowering logs the stage kind and the instructions around the failing one (`nvn2_lower.cpp`). |
| P5 First frame | ✅ | Title, difficulty choice, the opening cutscene and the character creator render at about 55 fps. |
| P6 Gameplay | partial | The first gameplay zone loads and plays, at 20-25 fps before the write-back fix below, with camera stutter, flickering textures and the player's body missing (only clothes and head draw); all three fixed since. |


### Bring-up findings

Each one cost a session; they are listed so the next one does not repeat the search.

- **The upscaler is a 2.3-million-word compute shader** (a neural network, 720p to 1080p). The NVIDIA driver needs minutes to compile it and a synchronous compile on the replay thread stops every draw. `vk_exec_draw.c` `raiders_upscaler` replaces its dispatch with a linear blit, and `vk_pipeline.c` `big_cs_defer` builds any other compute shader of over 400,000 words on a thread of its own.
- **The upscaler ends with an sRGB decode.** Both variants of the network (fixed and dynamic resolution) read the frame sRGB-encoded and finish with `x < 0.04045 ? x / 12.92 : ((x + 0.055) / 1.055)^2.4`, so the passes after it get linear colour. The linear blit that stood in for it left the values encoded: gameplay, which upscales 1536x864 to 1920x1080, looked washed out and soft, while scenes rendered at 1080p did not. `vk_exec_draw.c` `raiders_upscale` now runs `shaders/raiders_upscale.comp` instead (FSR 1 EASU on the encoded frame, then the decode); `DKB_RAIDERS_UPSCALE=blit` restores the blit.
- **Cube maps are made as 2D arrays.** The sky and probe cube maps are created as 2D-array textures of 6 layers and sampled through cube descriptors. `vk_texture.c` gives such images `CUBE_COMPATIBLE` for this game only (the same flag on every square array broke AMD drivers in other titles), and `vk_exec_draw.c` `get_view` accepts a cube view of them. Without it the cube conversion pass read a black stand-in and the whole ambient lighting was missing.
- **Cube compatibility only on 6-layer arrays (AMD).** From the title to the first gameplay zone the game samples
  three shapes of 2D array through cube views, all 256x256 with 9 levels and 6 layers (BC3, B10G11R11 and RGBA8; the
  log line "vk: cube view of a 2D-array texture" names each shape once, and a refused one). The old rule, any square
  array whose layer count is a multiple of 6, also flagged a 30-layer BC5 material array with 7 levels that is never a
  cube: a block-compressed, mipmapped array with `CUBE_COMPATIBLE` is what mkw-recomp and Savage Wind Recomp saw AMD's
  Windows driver sample wrongly past mip 0 (rainbow blocks that move with the mip level). `vk_texture.c` `create_tex`
  now flags exactly 6 layers. Not yet confirmed on an AMD GPU (issue #2, ROG Ally: a glitching sky texture).
- **AMD defaults (issue #14, RX 9070 XT, driver 26.10.1).** The game crashed at launch with the recorder thread and
  ran with `vk_recorder = 0`, so `vk_rec.c` `rec_begin` leaves it off on AMD GPUs. The sky and water came out
  posterized and the sky in streaks: the BC3 sky cube (6 layers, 9 levels, uploaded, never drawn into) carried block
  views on top of `CUBE_COMPATIBLE`, the mipmapped cube-compatible BC shape AMD's Windows driver samples wrongly past
  level 0. `vk_texture.c` `create_tex` gives cube-compatible BC images no block views on AMD
  (`TOTK_CUBE_BLOCK_VIEWS`). Not yet confirmed on an AMD GPU.
- **AMD's Windows driver: shader workarounds from other recomps (issues #2, #14, #29, #49).** The reports from RX 580
  to RX 9070 XT and the 890M share one picture: sky and water washed out, horizontal streaks and missing rows, the HUD
  and the characters correct; RADV players (#39, #46) report none of it, and Eglantine shows the same streaks on AMD
  (Eglantine-Community/Eglantine#642). Two final SPIR-V rewrites now run on AMD's own driver (`gfx_spirv.c`
  `gfx_spirv_final`), so they also reach the shaders the cache already holds:
  `spirv_vec_index.c` (NX2navi, Ryujinx's HasVectorIndexingBug) loads a uniform vector whose component index is
  computed (the translator's `c[n][i >> 2][i & 3]`) whole and selects the component, and `spirv_demote.c` (TotK
  Recomp #164) keeps a discarded fragment running as a helper where a derivative follows. Checked with `spirv-val`
  on the shader cache (300 and 34 rewritten modules, no error); not yet confirmed on an AMD GPU.
  `TOTK_VEC_INDEX_FIX` and `TOTK_DEMOTE` (0, 1) override them. Third, from XC2 Recomp, whose cloud sea showed thin
  flickering lines on AMD: a draw that samples a colour target it also writes reads a copy of it made just before the
  draw (`vk_exec_draw.c` `feedback_snapshot`, on by default on every GPU but NVIDIA's, `TOTK_FEEDBACK_SNAP`), as
  Maxwell's texture cache gives it the target's old content; Eglantine copies those targets on AMD too. The frame log's
  "copies" counts them. A copy of a target of 4096 pixels or more (the 6400x6400 ink map) is kept and gets only the
  areas painted since (`TOTK_FEEDBACK_SNAP_AREA=0` copies it whole). If the streaks stay, `TOTK_FEEDBACK=restart` is the next thing to try.
- **The AMD streaks and white haze: 69-byte vertices (issues #2, #14, #29, #49).** The frame dumps of #49 (RX 7800 XT,
  RX 9070) and the passes.txt of #29 show the streaks already in the depth pre-pass (pass 18 of the first zone's frame:
  horizontal lines of geometry depth across the sky; the linear depth and lighting passes after it only carry them on).
  That pass draws geometry (`vs b60abff7d38603c8`) from vertices of 69 bytes (0x483c = 268 x 69 bytes): RGB32F at 0
  and 12, RG32F at 32, RGBA32F at 40, RGBA16 at 56, R8 at 64, so three vertices in four fetch 32-bit floats from
  addresses that are not multiples of 4. Vulkan leaves that undefined; NVIDIA reads it as meant, AMD's own driver does
  not, and RADV players (#39, #46) do not see it. Eglantine found the same layout on a Radeon 780M
  (Djihads80/Eglantine PR 281). `vk_exec_draw.c` `vertex_repack` copies such streams before the draw, one buffer copy
  region per vertex, into a buffer with the stride rounded up to 4 (an attribute at a misaligned offset moves to a slot
  after the vertex, `vk_pipeline.c` `vk_pipeline_vertex_repack`), between the pass's end and its restart; the draw
  reads the copy. The alignment is Vulkan's: the size of a component, 4 for a packed format. The hub and the first
  mission also draw 4-byte attributes at offsets 10, 14 and 18 of 24- to 32-byte vertices; they are 2-byte aligned,
  which Vulkan allows for their formats, so they are not repacked (`DKB_VERTEX_REPACK_DWORD=1` repacks them too, 11-23
  draws a frame in the hub). `TOTK_VERTEX_REPACK` (on by default on AMD's drivers except RADV);
  `DKB_VERTEX_REPACK_ALL=1` repacks every stream of up to 4096 vertices and `=2` also moves every attribute: tests of
  the copies on NVIDIA (the title screen renders unchanged with both, at about 1 fps). The log names each repacked
  layout once ("vertex stream ... repacked"), the frame log (`TOTK_TRACE=gfx`) counts the draws ("vertex repacks").
  On an RX 9070 XT, black strips in Chowda Buried Ruins appear without the copy and are gone with it.
- **The raid fog's mesh is not copied.** The ground fog (`vs 2861ea9dd7b8fbfb`, `fs 18396978352433f9`) draws up to 43,644
  vertices of 16 bytes: a position and one weight. The game declares the weight as RGBA32F at offset 12, so three of its
  components are the next vertex's position, and the shader reads only the first. The check above took that as a layout
  to repair and copied the mesh in 87,288 regions before every draw, about 9 ms of GPU time a frame. Now an aligned
  attribute that runs past its vertex only with components the shader does not read (`spirv_input_components`) gets a
  format without them, here R32F, and needs no copy. `TOTK_VERTEX_NARROW=0` copies it again, `ab` alternates.
- **The AMD device faults: BC stand-ins that are not whole blocks (issues #28, #55, #59, #61; probably #5 too).**
  Every AMD Windows crash log ends a few draws after a 2D BC render target is drawn through a stand-in whose level is
  not a multiple of 4 texels (1370x1675 through 343x419, 724x834 through 181x209, 1590x1875), with a device fault
  "write invalid" at a page of GPU memory. `vk_exec.c` `bc_copy_back` copied the stand-in into the level with an
  image copy whose extent counts stand-in texels, one per block: 1372x1676 texels into a 1370x1675 level, past the
  image (VUID-vkCmdCopyImage-dstOffset-00151). NVIDIA clips it, AMD writes past the image. Such levels now go back
  through a buffer (`bc_copy_buffer`), whose copy into the image takes the level's size in texels and may end inside a
  block. `TOTK_BC_COPY_BUFFER=0` restores the image copy. NVIDIA has block views for these images and never draws
  through a stand-in; `DKB_BC_STANDIN_2D=1` takes them away from 2D BC images, as AMD's driver does. With it, the
  player's 128x128 BC4 opacity mask goes through stand-ins, its 2x2 and 1x1 levels through the buffer, and the body
  is drawn in the hub (RTX 3050). Not yet confirmed on an AMD GPU.
- **Linux shadow storage is made at a pool's first GPU use** (`vk_memory.c` lazy_enabled), as Windows imports are.
  Made at nvnMemoryPoolInitialize, every CPU-visible pool doubled its guest memory in host-visible GPU memory: 3271 MiB
  in 6551 pools at frame 600 on a Z2 Extreme, of which the GPU had used 14 pools of 20 MiB. The Z2 then stalled 7 to
  16 s per frame entering a run and locked up (issue #56), and a Steam Deck lost its device loading the tutorial with
  its host heap at 4643 MiB of a 3072 MiB budget (issue #58). With `TOTK_SHADOW=1` on Windows the same mission route
  ends with 178 MiB of shadows in 201 pools instead of 3816 MiB in 7709, and renders the same (RTX 3050).
  `TOTK_POOL_LAZY=0` makes them at once again. Not yet confirmed on the Deck or the Z2.
- **Bananza's light-quad skip does not apply** (`light_quad_fault_skip`): those quads are this game's lighting.
- **Frame dumps.** `TOTK_DUMP=key` and F9 dump a frame; `TOTK_DUMP_PAIR=1` the next one too; `TOTK_DUMP_MIN_DRAWS=N` copies images only of passes with N draws or more (a full frame has 350 passes and the PNGs take minutes otherwise); `TOTK_DUMP_UBO=1` prints 32 uniform vectors per stage; `TOTK_DUMP_BUF=cs5` follows the buffer bound as compute SSBO slot 5. `TOTK_DUMP=probe` starts a dump by itself when the 78-layer reflection arrays are baked. The `hang:` lines the host writes after 10 s without a present name every guest thread, with its native stack.
- **The 880x880 passes are the hub's ink.** FS `3f6af34afb0c405a` (VS `245a619125222d33`) is drawn about 285 times per frame into 880x880 targets in the character creator and the hub; in the levels the same pair draws into targets of other sizes, 90-170 times per frame. `vk_exec_draw.c` `raiders_skip_880` used to skip it at 880x880, when it held the character creator at 18-19 fps, and the hub's ground then took no ink. After the later fixes drawing it costs no measurable frame rate, so it is drawn by default; `TOTK_RAIDERS_SKIP_880=1` skips it again.
- **GPU profile.** `DKB_GPU_PROFILE=1` (`vk_gpuprof.c`) writes a timestamp after every draw, dispatch and op and logs every 10 s the shader pairs and ops that cost the most GPU time per frame. On NVIDIA a timestamp does not wait for the draws before it, so mode 1 charges a frame of rendering to the first full barrier (it showed up as "mirror write-back"). `DKB_GPU_PROFILE=2` ends the pass and drains the GPU before every timestamp: slow, but each entry is then the real cost. Do not leave mode 2 set in a PowerShell window used for normal play. `perf.c` adds "GPU busy" per frame to the frame-time report and `vk_sync.c` a 10 s submission-latency report.
- **The narrowed write-back's extent comes back down (issue #46).** The 53 MiB span's learnt extent only grew, so
  one transition that wrote all of it (a level load) left every later write-back comparing the whole span: 35 fps
  against 55 on an RX 9060 XT under RADV, from the ForFans team's measurements. `vk_memory.c` `wb_decay` lowers it
  after 8 whole compares whose largest extent is at most half of it; `DKB_WB_DECAY=0` keeps the old rule. Their
  striped scanning (frame pacing) is not taken.
- **Write-back by difference (the gameplay frame rate).** In gameplay one compute shader (`996db3ac4cf84b14`, one thread) writes a few 112-byte records through a storage pointer of unknown size, so the binding reaches the end of its pool: 53 MiB of the VRAM mirror went back to guest memory every frame, 10-18 ms of GPU time over the PCIe 3.0 bus of the test machine (Ryzen 5 4500, RTX 3050). `vk_memory.c` "write-back by difference" snapshots a written span of 8 MiB or more bound by a dispatch; at the end of the submission `shaders/mirror_diff.comp` stores only the 16-byte blocks that changed. Smaller spans are usually rewritten whole and the copy engine moves them faster (a 256 KiB threshold cost the dialogue scene 20 fps). The first version crashed the GPU (a write at address 0) on entering gameplay; the current one skips pools whose buffers are gone and no longer crashes. `DKB_MIRROR_DIFF=0` turns it off. `vk_memory.c` `wb_tally` still logs the sources of any submission that writes back 8 MiB or more.
- **Ruled out for the flicker:** stale VRAM mirrors (`TOTK_MEMORY=verify` found 0 mismatches, `TOTK_MEMORY=import` still flickers), completion-thread latency (side effects under 0.05 ms per wake), and the formerly untranslated material shaders (all translate now, no visual change).
- **The flicker, the green tint and the camera stutter were one race** (fixed). The game writes the next frame's data right after a present with no fence, relying on the console's GPU having read the frame already. Here the GPU finishes the frame up to 25 ms after the submit, so in the dialogue scene every other frame was dark with Pasquale and the clothes tinted green, gameplay textures blinked, and frame times alternated (16/70 ms), which is the camera stutter. `nvn_api_core.c` `nvn_submit_wait_mode` makes `nvnQueuePresentTexture` return only once the GPU finished everything submitted before it (`DKB_SUBMIT_WAIT=2`, the default for this target; `=1` waits after every submit and costs gameplay about 4 fps; `=0` turns it off). Measured on 600 flight-recorder thumbnails of the dialogue: the 90th percentile of the frame-to-frame difference went from 45 to 5. Slowing frames down hides the flicker too, which is why full-size `TOTK_SHOTS` series showed none.
- **Game steps beside the graphics work (`TOTK_LOGIC_OVERLAP`, handhelds).** Below 60 fps a frame runs two or more game
  steps, and all but the first start only after the previous present, which waited for the GPU (above): game, replay and
  GPU time add up. With the setting the present returns once the frame is replayed, and the game thread waits for the
  GPU right before it builds the next frame (`raiders_tick.c` `present_wait`, `nvn_api_core.c`
  `nvn_present_wait_later`), so those steps run while the GPU draws. The draw still writes only after the GPU is done.
  It works only with shadow storage (`TOTK_SHADOW`, the default on Linux), where the GPU reads a copy made at the
  submit; with imported memory or the mirror the steps would write what the GPU still reads. What the steps write into
  buffers a compute shader still writes stays at the write-back (`wb_merge.h`, `DKB_WB_BASE=0` as before). In Advanced under
  Scheduling where it applies, off by default, on with the Steam Deck profile.
- **The processor's clock on handhelds (`TOTK_CLOCK_HOLD`, Linux, off by default).** In calm scenes the replay keeps its
  core busy only about half the time, and the processor lowers that core's clock, so the frame takes longer although power
  is left. With the setting a thread of the idle class spins on the core that replays (`nvn_api_core.c` `clock_hold`,
  `platform/linux.c` `plat_clock_hold`); it runs only when nothing else wants the core and changes no system setting. It
  costs battery. In Advanced under Scheduling on Linux.
- **Deferred uniform updates.** About 1,100-1,250 `UPDATE_UB` per gameplay frame each ended the render pass and drained the GPU twice. `vk_exec_draw.c` (see `UBD`, `ub_shadow`, `vk_exec_ub_flush`) now binds an updated block as a transient copy (the block's submit-time snapshot with the updates applied in order) and writes the updates into memory at the next pass break (`vk_exec.c` `barrier_to`). All updates are deferred in gameplay (the log line "uniform updates: N deferred"); `DKB_UB_DEFER=0` restores the old path. `DKB_GPU_PROFILE=2` cannot show the gain: its per-op barrier flushes the deferred copies.
- **The ink at the mission boss (30 fps).** In missions the ink is painted into a 6400x6400 map, one pass per splat with an `UPDATE_UB` of the splat's block before it. With many enemies one submission carries up to 7,985 updates, past the 4,096 entries of the update ring (`vk_exec_draw.c` `UPD_N`), so every later update went back to the in-place path: up to 1,958 a frame, each ending the ink pass behind a full barrier, and the boss held 30-45 fps with up to 24 ms of GPU time a frame; with the larger ring it runs at full rate. The ring holds 32,768 now. With `TOTK_TRACE=perf` the log names what ended the render passes every 600 frames (`vk_exec.c` `pe_note`: "pass ends per frame", all passes and those of 4096 pixels or more) and why uniform updates were written in place (`vk_exec_draw.c` `ubw_note`: ring full, over 64 KiB, or the snapshot's reason from `vk_usnap.c` `vk_usnap_why`).
- **Why gameplay held 30 fps, and the fix (28-31 fps to 56-59).** `DKB_TIMELINE=<present>` (`perf.c` `perf_tl`) logs four frames of submits, sync waits, GPU completions, presents and vsync ticks; `DKB_GPU_PROFILE=3` (`vk_exec.c` `gp3_stamp`) times each render pass and dispatch with one drain at its end, and charges the GPU's idle time to "(between command buffers)" and "(between submissions)". In the first zone the passes cost about 8 ms, but the GPU spent 20 ms a frame between command buffers: the VRAM mirror re-uploaded 56 MiB a frame. Its source was a round trip: `vk_exec_draw.c` reports every GPU-written range at completion (`vk_gpu_written`), which stamped the pages like a CPU write, and the next submission copied the 53 MiB storage span (pool `0x582f87000`, flags 0x24) from guest memory back into the mirror it came from. `vk_memory.c` `vk_gpu_written` now gives such writes a generation of its own (`gpu_gen`) that `mirror_sync` skips, unless the page also has a CPU write the mirror has not copied; uploads fell to 0.36 MiB a frame and `TOTK_MEMORY=verify` compared 6 million pages with no mismatch. `DKB_MIRROR_GPU_SKIP=0` restores the old stamps. The log line "mem: mirror upload source" names the pools of any window that uploads 4 MiB or more per submission.
- **Uniform copies sized to what the shader reads.** The deferred updates bound 64 KiB transient copies (the translator declares every bank as 4096 vec4), about 70 MiB of `memcpy` a frame on the render thread. `vk_pipeline.c` `ubo_read_bytes` reads from the SPIR-V the extent each uniform block is read at when all its indices are constant (506 of 960 blocks), and `ub_shadow` copies only that: 0.3 KiB per copy on average. `DKB_UBO_READ=0` copies the whole bound range.
- **The `tex_lock` wait at each submit (fixed).** `DKB_TEXLOCK_PROF=1` (`vk_texture.c` `lock_at`) logs every 600 presents, per function, how long `tex_lock` is held and waited for. The render thread waited 1.3-1.5 ms a frame in `vk_texture_new_submit` while a game thread held the lock in `vk_texture_write_back_small`: after each fence wait it read two small render targets back through the upload batch, behind all the GPU work queued since. Skipping the lock when busy, or releasing it during that readback, brought the flicker back in the dialogue: the next submission must not be recorded before the storage holds the render. Now a target that went back once is copied to a host buffer right after each of its renders, in the same command buffer (`vk_texture_prefetch_flush`, from `vk_exec.c` `vk_exec_pass_end`), so the write-back at the fence is a copy into storage under the same lock and in the same order: hold time 0.06 ms a frame, the submit's wait 0.05 ms, 99.9% of the write-backs from the prefetched copies. `DKB_WB_PREFETCH=0` reads back at the fence as before.
- **Staged mirror uploads, and what they did not fix.** `vk_memory.c` `stage_ranges` copies the pages a mirror needs on the CPU at record time instead of reading guest memory when the GPU runs the copy (`DKB_MIRROR_STAGE=0` turns it off; at most 8 MiB per prologue, a new pool's first whole copy still goes straight). With it, `DKB_SUBMIT_WAIT=0` still flickers, so the present wait stays; it also costs less than it seemed (16.9 against 17.6 ms a frame without it). `DKB_MIRROR_DIFF_MIN=<KiB>` lowers the write-back-by-difference threshold for experiments.
- **The GPU fault on entering gameplay (fixed, to be confirmed over more runs).** Runs ended with a device fault (a write at 0, or a read at an address no buffer ever had) right after "write-back by difference on". `DKB_GPU_CHECKPOINTS=1` with `TOTK_CRUMB_BIND=1` put it in the difference dispatch itself (`vk_memory.c` `diff_run`, named "MIRRDIFF" in the report): it pushed its descriptors through the device function pointer instead of `rec_push`, so the push went into the replay part on the replaying thread while the recorder thread (`vk_rec.h`) was still making the commands queued before it. The more work queued at that point, the likelier the collision: the upscale shader made it happen on nearly every run.
- **The player's missing body (fixed).** The characters' colour pass draws with depth EQUAL against their own depth pass, and the body was absent from that depth pass: its draw (`vs 073923a348551a68`) alpha-tests an opacity mask, a 128x128 BC4 texture the game builds at the outfit's load. It draws two masks into R8 targets, combines them with two BC4 textures and encodes the result through an RGBA16UI view of the mask's blocks, one pass per level. One of the two inputs sits in a pool with `CPU_NO_ACCESS` (flags 0x21) whose storage holds the game's data; `vk_texture.c` `tex_mirrored` made every texture of such a pool GPU-owned, so it was never uploaded, the combined mask was zero and the body's alpha test discarded it. Block-compressed textures of `CPU_NO_ACCESS` pools that are not compressible are now mirrored. Found with `TOTK_DUMP=bcview` (the dump starts at the first draw into a BC block view), `TOTK_DUMP_VBUF=1` and `DKB_DUMP_UBO=<n>`.
- **Resolution: 1440p and 4K are the game's own modes** (`raiders_res`, the *Resolution* row of the F1 menu's
  graphics group). The graphics module's resolution update (`main+34eb2c0`) caps the output by a table at
  `main+4162c24` (640x480, 720x480, 1280x720, 1600x900, 1920x1080, 2560x1440, 3840x2160) indexed by the operation mode
  and by `nn::oe::GetCurrentGraphicsScale`, which `main+3e91510` stores in the resolution object's `+0x549`: docked,
  index `6 - scale` (0 is 3840x2160, 1 is 2560x1440, 2 is 1920x1080); handheld, 1280x720 at scale 2 and 1920x1080
  below. From that output it derives the size factors of its 39 render targets (`+0x528`, applied in `main+34e0980`),
  the 3D scene (four fifths of the output) and the window crop; its window textures are 3840x2160 in every mode. The
  host answered 2, Bananza's choice, so the game held 1080p docked and 720p handheld. `ov_system.c`
  `ov_graphics_scale` answers 2, 1 or 0 for `raiders_res = 1080p | 1440p | 2160p`. Checked at the title screen: docked
  4K presents 3840x2160 at 47 fps on the RTX 3050, handheld above 1080p presents 1920x1080. Not yet run through a
  mission at 4K. Not live: the game reacts to the graphics-scale notification (`main+3e91528`, message 0x12c), which
  the host does not send yet. `Gyml/Default.game__gfx__parameter__ModuleParam.bgyml`'s `ResolutionSetting` does not
  set the resolution: the game kept 1280x720 handheld with its `Handheld` values at 1440. Its `EnableNdsr`, absent
  from the shipped file and on by default, does turn the upscaler off: the 3D is then drawn at the output's size
  (`raiders_3d = full`, the *3D quality* row; `resolution.c` `raiders_scene_build` adds the key, and `romfs.c`
  `raiders_scene_overlay` serves the file). `NdsrInputResolution = 1080` there changed nothing. On an RTX 3050 the hub
  runs at about 60 fps at 1080p and 45 at 4K with it.
  Full-size 3D needs a larger render-target heap: agl's `DynamicTextureAllocatorMem` (307200 KiB in
  `System/HeapSize/Product.Nin_Ounce_NVN2.HeapDef.byml.zs`, carved from `Graphics`, size -1) is sized for the 3D at two
  thirds of the output and ran out early in the fourth mission, map 4 (the target lookup in `main+32a5f00` read its null
  result at `main+32a7ca8`). With `raiders_3d = full` only, `romfs.c` `raiders_scene_overlay` also serves the HeapDef
  table with that heap at 2.5 times its size (`resolution.c` `RAIDERS_DTA_EXTRA_KIB`, 768000 KiB) and `memory.c` adds the
  same to the application pool, so no other heap shrinks. Enlarging only the pool size the module setup reads
  (`main+34deff0`) does not work: the heap cannot hold it and the game stops at start.
  Below two thirds, `raiders_3d = balanced | performance | ultra` (59, 50 and 33 % of the output, live) shrinks the 3D
  and leaves the HUD at the output's size. From VitrelArc's fork: each view asks the game's upscaler for its size, once a
  frame (`main+34197ec`, a call of `main+320bc80`); `recomp/raiders_3d.py` (set `raiders3d`, 65536 only) sends that call
  to `runtime/raiders_3d.c`, which answers with the smaller size, never above the one the game chose. A view that the game does not enlarge (the
  workshop's menu) gets the whole output's size and keeps it: nothing scales it up afterwards. The FSR 1 stand-in
  takes any input size. The menu lists `ultra` at 2160p only.
  `raiders_res = 900p | 720p` shrinks the whole docked output instead, HUD included: `resolution.c`
  `raiders_low_res_init` writes the size over class 2's table entry (index 4) at boot. Handheld and ultrawide ignore it.
- **Game speed below 60 fps (fixed tick, `auto` by default on Raiders).** The frame object (x19 at `main+0x31b90a8`)
  holds a target rate at `+0x2b0`, fixed at 60 (`+0x2b8`), from which the game takes its step, 60 / rate (float at
  `main+0x4d24ef0`). Writing the real frame rate there keeps walking and animations at the clock's speed but breaks the
  physics: at 30 the held jump rises about twice as high, its gravity being per frame, and shots fly too far. A fix has
  to run the game's logic at 60 steps a second, not lengthen the step. `raiders_tick` (`TOTK_RAIDERS_TICK`) does that:
  `recomp/raiders_timing.py` (set `raiderstick`) points the calc call of sead's procFrame (vt[0xf0] of the framework)
  at a host function (patch page `+0x340..+0x38f`), and `runtime/raiders_tick.c` runs the game's own calc there. `auto`
  runs as many calcs as keep 60 a second (at most 4 per shown frame; isolated or paired loading stalls of 50 ms or more
  resume with 1 step while sustained low frame rates catch up from the third slow frame, and gaps over 0.25 s drop debt);
  `2` to `4` force that many every frame; `once` runs one through the hook (the baseline for comparisons); `0`, `off`,
  `false` or `no` disable the patch set. Render setup runs on the first calc of a frame and render jobs and finalization
  on the last, so a frame with several calcs still draws one consistent picture. In automatic catch-up (`n >= 2`), a
  hook on `WaitEvent(fw+0x1e8)` (`0x31b8ec8`, fingerprinted on `0x31b8eb0`) consumes the prior present event (and drains
  async replay when enabled) before calc 2 so the second calc does not overwrite uniform ring data still needed by the
  prior frame; forced test modes keep the original order because `TOTK_RAIDERS_TICK=2` hung at boot (`procFrame 17`) with
  the early wait. `TOTK_RAIDERS_TICK_SLOW=<ms>` sleeps before every frame's calcs, to test low frame rates unattended. A
  `tick:` line every 5 s gives calcs and frames per second. The routines are found by fingerprint on 65536; an update
  that changes them leaves the hook off (a line in the gen log). Known issues: the extra calcs of a frame read the same
  input sample; forced `2` steps a frame skips the early present wait due to the boot hang (cause open); slight
  loading-screen flicker can still occur occasionally (severely reduced by the stall guard and early present sync, with
  no loading-icon flicker seen in a 35.5-minute play test); audio crackling has been reported in long uncapped sessions;
  squid-form ground ink checks (moving slowly on inked ground or staying fast off inked ground) and severe performance
  degradation past floor 2 in raid stages are under investigation.
- **Frame rate above 60 with the fixed tick (experimental).** With `raiders_tick` on, the present pacer follows
  `fps_limit` (`TOTK_FPS_LIMIT`: 30 to 360, `display` or `unlimited`, live) instead of the game's 60 Hz interval
  (`nvn_api_obj.c` `present_period` asks `raiders_tick_period`). `auto` keeps 60 calcs a second at any limit: above 60
  some frames are draw-only, running the calc with only the game sequencer delegate skipped, so render setup, jobs and
  finalization redraw the current state; the draw hand-off then skips the post-draw game callback (one more load site,
  `0x34e9004` on 65536, fingerprinted with the other render routines), which shares a job graph and a state word with
  the sequencer. `once` with `unlimited` runs one calc per frame at any rate: a benchmark, the game runs fast. A
  draw-only frame that meets a command list the game is still re-recording goes without that list instead of failing
  on its released handle (counted as `dead command handles skipped` in the `tick:` line; the first eight are logged
  with the handle's history); anywhere else a dead handle stays fatal, and the fatal now names when and by which caller
  the handle was released. NVN recordings are now reference-counted through replay so `AddControlMemory` cannot free a
  submitted recording in flight, and `frame_rate.c`'s world clock, `fps:` reporting, `raiders_mouse.c`'s orbit timeout,
  and the performance overlay's frame-limit query all follow the Raiders tick. Known issues: loading-screen icons have
  been reported to flash as solid squares above 60 fps in earlier builds (not seen in the latest 35.5-minute uncapped
  session, still unconfirmed fully resolved); slight loading-screen flicker can still occur occasionally; audio
  crackling has been reported uncapped; squid-form ground ink checks and raid-stage floor 3+ slowdowns are under
  investigation; above about 190 fps the render thread's replay (NVN to Vulkan) is the limit.
- **Mods** (`mods` next to `romfs-index.bin`, or `TOTK_MODS`; 0 turns them off): `romfs.c` `mods_load` adds each
  `mods/<mod>/romfs` to the RomFS overlays without a manifest; of two mods' files, the later folder name wins.

- **Ultrawide** (`raiders_wide`, the *Ultrawide* row of the F1 menu's picture group: off, 21:9 = 2560x1080,
  32:9 = 3072x864). The output size is set by `main+34eb2c0`: the size the display mode asks for (3840x2160 docked,
  times a per-class float, 0.8 at class 1) capped by the table at `main+4162c24`, then stored at the resolution
  object's `+0x10`. It recomputes only when the class changes, so at class 0 (2160p, the object's initial state) the
  table is never read. `resolution.c` `raiders_wide_init` writes the wide size over the class 1 entry at boot and
  `ov_graphics_scale` reports class 1: the game composes 2560x1080 (window crop 2560x1080, 3D scene 1707x720). 3072 is
  the widest class 1 asks for. The cameras are sead's `PerspectiveProjection` (constructor `main+3d76360`: tan of half
  the fovy at `+0xac`, aspect 16/9 at `+0xb0`); its matrix (`main+31f1940`, a vtable entry six functions also call
  directly) gets the output's aspect from `raiders_wide_projection`, run at that function's entry through
  `cpu.h` `FN_ENTER` for every caller; projections at other aspects (shadows, probes) stay. The HUD keeps its 16:9
  layout, centred. Checked on an RTX 3050 in the first zone at 60 fps, windowed and fullscreen on a 2560x1080 screen.
  `FN_ENTER` calls the host at every guest function entry while it is on; a lifter patch at `main+31f1940` would
  remove that cost.
  Wider sizes (issue #13: 3440x1440, 3840x1600, 3840x1620, 3840x1080): the per-class factor is a pair of floats in the resolution
  object (`+0x208 * mode + 0xf0 + class * 8 + 0x1e4`, x then y). `raiders_wide_scale`, run at `main+34eb2c0`'s entry,
  sets class 1's 0.8 to 1.0 in both modes, so the game asks for 3840x2160 and the table caps it. 3840 is the limit:
  the window textures are 3840x2160 whatever the class. Checked at 3840x1600 (window crop 3840x1600, 3D scene
  2560x1067) on an RTX 3050.
  The HUD's scissor panes (`scr1`, in 23 layouts) are scaled to the whole width by the game, not to the 16:9 middle, so
  the coin counters showed no digits. `raiders_wide_scissor` corrects the rectangle at the two `SetScissor` calls that
  come from such a pane (`main+36a9ddc`, `main+36a9eac`). Checked at 2560x1080 in the camp against 16:9. Open: the fire of
  a full special gauge, reported as missing or misplaced in ultrawide, was not reproduced.

### Lifter gaps found and closed

The DKB lifter had all Switch 2 additions except two instructions used by this game's `sdk` (62 sites total):

- `PACGA` (ARMv8.3, 58 sites in `sdk`): returns 0, like the other pointer-authentication instructions, because the
  host never signs or authenticates pointers and the guest only compares hashes it computed itself.
- `FNEG`/`FABS` on eight half-precision lanes (`fneg v2.8h`, 4 sites in `sdk`): lowered to a 128-bit XOR/AND with
  `0x8000800080008000` per 64-bit half in `recomp/simd_c.py` (`misc2_fp16`).

`recomp/gen.py --exefs <update exefs> --out generated/raiders` now reports `0 unsupported` for all three modules, and
the generated C passes `clang -fsyntax-only -std=gnu11` with `runtime/` on the include path.

## Next steps

1. ~~**Build skeleton for this game.**~~ Done: `tools/build_game.py --version raiders` compiles the runtime against
   `generated/raiders` and links `spr-recomp.exe`, without DKB's patch sets. A target with no
   `tools/data/expected-<target>.json` records the SHA-256 of its own ExeFS (`--exefs`), so nothing derived from the
   dump enters the repository.
2. ~~**Import survey.**~~ Done (see "Host surface"): no import needs a host implementation; the 14 outside
   `sdk`/`subsdk0` are weak and bind to NULL.
3. **First boot.** Keep generated code and the loaded ExeFS on the same version. Investigate the host access violation
   in `nnMain` after the RomFS mount and NVN/HID initialization, then continue toward the first frame.
4. ~~**Loose RomFS.**~~ Done: `tools/romfs_index.py` indexes the extracted Raiders directory and `runtime/romfs.c`
   opens files in place; no packed image or second multi-gigabyte copy is needed.
5. **NVN 2 survey.** Log every `nvnBootstrapLoader` table entry this game touches and every new command-buffer mode
   before recording anything, as DKB did for its 51 new NVN 2 calls.
6. ~~**Shaders.**~~ Done: every seed stage lowers (see P4). Rerun `spr-recomp.exe --prepare-shaders` after lowering changes.
7. **Gameplay frame rate.** About 59-60 fps in the first zone at vsync (1% low about 42). What is left: frames of 35-50 ms
   every few seconds whose time is mostly outside the replay (`TOTK_PROFILE_SLOW=<ms>` dumps every thread's chains of
   such a frame), and the main submission's replay (8-10 ms on the game's render thread).
8. ~~**The missing body.**~~ Done (see P6).

## Rules kept from DKB Recomp

- Generated C is never edited by hand; change `recomp/` and regenerate.
- `recomp/layout.py` alone decides module bases.
- Lifter changes come with the differential tests in `tests/diff` where the instruction space is synthetic.
- Nothing from the game enters the repository: no assets, no extracted archives, no shader blobs.
