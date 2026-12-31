#pragma once
// The mask that tells FSR's upscaling where not to trust the frames before (AMD calls it reactive): made by comparing this
// frame's picture with the last one, moved by the motion vectors (shaders/fsr3_reactive.comp). Replay thread.
#include "vk.h"

typedef struct {
    VkImageView color, last;    // the pictures of this frame and of the last one, in the upper left of their images
    VkImageView motion;         // R16G16_SFLOAT, w x h, as VkFrameInputs.motion
    VkImageView mask;           // R8_UNORM with storage, w x h: 0 trust, up to 0.9 do not
    uint32_t w, h, last_w, last_h;
    int linear;                 // linear colour, which may go above 1; else sRGB-encoded
} VkUpscaleMask;

// Records the pass into cb, every image in GENERAL. The caller puts a full barrier before and after, and binds its own state
// again. 0: nothing was recorded, this device cannot do it (logged once).
int vk_upscale_mask_record(VkCommandBuffer cb, const VkUpscaleMask *m);
void vk_upscale_mask_release(void);   // device idle, before it goes away
