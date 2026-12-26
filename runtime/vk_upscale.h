#pragma once
// The temporal upscalers of Splatoon Raiders' 3D scene (TOTK_RAIDERS_UPSCALER = fsr3, fsr4 or dlss): instead of FSR 1,
// which stretches one frame, they collect the detail of the last frames, each drawn moved by a part of a pixel. With the
// scene at the output's size (TOTK_RAIDERS_3D = full) they are its anti-aliasing. vk_frame_inputs.c calls all of this from
// the replay thread, with the texture and slot locks not held.
#include "vk.h"
#include "vk_exec.h"
#include "vk_frame_inputs.h"

// Reads the setting when any changed and asks for the frame inputs accordingly. Cheap: called before every pass.
void vk_upscale_poll(void);

// The offset, in render pixels, this frame's scene is to be drawn with: 0 0 unless the last frame went through an
// upscaler with the same depth image and size. The same answer for every call of a frame.
void vk_upscale_jitter(uint64_t frame, VkImage depth, uint32_t w, uint32_t h, float j[2]);

// What to add to the mip level of the textures of draws with such an offset, so that they show the detail of the output's
// size: AMD's and NVIDIA's log2(render size / output size) - 1.
float vk_upscale_bias(void);

// Upscales src, the tone-mapped linear picture without the HUD at the size of in, to dst (which may be src). Outside a
// pass. depth: the scene's depth image of the frame. 1: done, the caller's bound state is forgotten and dst written; 0:
// nothing was done.
int vk_upscale_record(VkExec *ex, const VkFrameInputs *in, VkImage depth, const VkTexImage *src, const VkTexImage *dst);

void vk_upscale_release(void);   // device idle, before it goes away
