#pragma once
// AMD's FSR frame generation for vk_framegen.c (TOTK_FRAME_GEN = fsr3 or fsr4): from the game's last two frames and the
// inputs of vk_frame_inputs.h it writes the frame half way between them. The DLLs are AMD's and the user's to put into
// the folder "fsr" next to the executable (docs/dkb-framegen.md); without them nothing here does anything. All calls
// come from one thread at a time: vk_framegen.c holds its lock around them.
#include "vk.h"
#include "vk_frame_inputs.h"

// Readies generation at w x h, the size of the shown picture, in fmt: R8G8B8A8_UNORM holding sRGB or A2B10G10R10_UNORM
// holding Rec. 2020 PQ (the game's own HDR mode), for scenes rendered at up to render_w x render_h (0: not
// known yet, then as large as the picture). want is 4 or 3. Returns the version that is ready, 4 or 3 (3 also where 4 was
// wanted and this GPU or folder has none), or 0 while there is none: it is still being made on a thread of its own, which
// takes seconds the first time because the driver compiles AMD's shaders, or it cannot be had (logged once; *never is
// then 1). Call it for every frame; it costs nothing when nothing changed.
int vk_ffx_open(VkCtx *c, int want, uint32_t w, uint32_t h, VkFormat fmt, uint32_t render_w, uint32_t render_h, int *never);

// Whether the picture without the HUD can be given to AMD's code: it is compared with the shown one pixel by pixel, so
// it must have its size and format. Without it version 3 drags the HUD along with the scene behind it.
static inline int vk_ffx_hudless_ok(const VkFrameInputs *in, uint32_t w, uint32_t h, VkFormat fmt) {
    return in->hudless.image && in->hudless.w == w && in->hudless.h == h && in->hudless.format == fmt;
}

// Records the frame between the one before and color into made, both of the opened size and format and in GENERAL.
// The caller puts a full barrier before and after. Every frame has to pass through here for the next one to have a
// history; reset says that color does not follow the frame of the last call, and made then holds nothing of use. ms: the
// time since the frame before. 0 when AMD's code refused, which ends that version for the session.
int vk_ffx_record(VkCommandBuffer cb, const VkFrameInputs *in, VkImage color, VkImage made, float ms, int reset);

// Hands back what can be handed back: for frames that do not use it, any number of times. FSR 4 keeps its memory (about
// 600 MB) until the program ends, see vk_ffx.c. Waits for the device when there is something to free.
void vk_ffx_close(VkCtx *c);
void vk_ffx_release(VkCtx *c);   // device idle, before it goes away: also waits for the thread
