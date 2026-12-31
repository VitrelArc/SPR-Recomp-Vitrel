#pragma once
// DLSS for vk_upscale.c (TOTK_RAIDERS_UPSCALER = dlss), Splatoon Raiders only. What Bananza uses of vk_dlss.c is in vk.h.
// Replay thread.
#include "vk_frame_inputs.h"

// 1 when NVIDIA's NGX and its DLSS model are ready; the first call starts them. 0: they cannot be had (logged once).
int vk_dlss_open(void);

// Records DLSS of color (an image of exactly in->depth.w x h) into out, both in GENERAL; hdr: linear colour that may go above
// 1, else sRGB-encoded. The caller drains the recorder first, puts a full barrier before and after, and binds its own
// state again. 0 when NGX refused, which ends DLSS for the session.
int vk_dlss_upscale(VkCommandBuffer cb, uint64_t fence, const VkFrameInputs *in, const VkInputImage *color,
                    const VkInputImage *out, int hdr, int reset);
