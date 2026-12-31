#pragma once
// AMD's FSR upscaling for vk_upscale.c (TOTK_RAIDERS_UPSCALER = fsr3 or fsr4): from the scene drawn small and moved a
// little every frame, and the inputs of vk_frame_inputs.h, it makes the picture at the output's size. The DLLs are the
// user's (vk_ffx_api.h). All calls come from the replay thread, but for vk_ffx_upscale_release.
#include "vk.h"
#include "vk_frame_inputs.h"

// Readies upscaling to w x h from any size up to it; rw x rh is the one it will get first. hdr: linear colour that may go above 1; else sRGB-encoded colour. want
// is 4 or 3. Returns the version that is ready, 4 or 3 (3 also where 4 was wanted and this GPU or folder has none), or 0
// while there is none: it is still being made on a thread of its own, or it cannot be had (logged once; *never is then 1).
int vk_ffx_upscale_open(VkCtx *c, int want, uint32_t rw, uint32_t rh, uint32_t w, uint32_t h, int hdr, int *never);

// Records the upscaling of color (its upper left in->depth.w x h) into out, of the opened size; both RGBA16F and in
// GENERAL. fence: the submission's timeline value (VkExec.fence). mask: where not to trust the frames before (R8_UNORM,
// in->depth.w x h, GENERAL), or NULL. The caller drains the recorder first, puts a full barrier before and after, and binds
// its own state again. ms: the time since the last frame; reset: this frame does not follow it. 0 when AMD's code refused,
// which ends that version for the session.
int vk_ffx_upscale_record(VkCommandBuffer cb, uint64_t fence, const VkFrameInputs *in, const VkInputImage *color, const VkInputImage *out,
                          const VkInputImage *mask, float ms, int reset);

// Whether the opened version reads that mask, by its own word.
int vk_ffx_upscale_takes_mask(void);

// Frees version 3's memory once the GPU is done with its last dispatch, until then it does nothing: call it again while
// something else upscales. Version 4 keeps its own, see vk_ffx_upscale.c.
void vk_ffx_upscale_close(void);
void vk_ffx_upscale_release(void);   // device idle, before it goes away
