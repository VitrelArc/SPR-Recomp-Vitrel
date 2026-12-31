// AMD FSR 3.1 temporal upscaler (vk_fsr3.cpp), built from its source: the FidelityFX SDK 1.1.4's upscaler
// (third_party/FidelityFX, MIT) on its Vulkan backend. vk_upscale.c uses it where AMD's DLLs are missing or do not exist
// (vk_ffx_upscale.h), with the same inputs. Plain C interface: the SDK is C++. All calls come from the replay thread, but
// for fsr3_release.
#pragma once

#include <stdint.h>
#include <vulkan/vulkan.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    VkImage color;              // the picture, in the upper left w x h of the image (level 0, layer 0), linear; HDR
                                // may go above 1
    VkFormat color_format;
    uint32_t color_w, color_h;  // the size of that image
    VkImage depth;              // R32F copy of the scene depth, w x h, 0 near, 1 far
    VkImage mv;                 // RG16F, w x h: last frame's position minus this frame's, pixels, without the jitter
    VkImage reactive;           // R8, w x h: where not to trust the history, 0..1; VK_NULL_HANDLE: trust it everywhere
    VkImage out;                // RGBA16F with storage, ow x oh: the upscaled picture
    uint32_t w, h, ow, oh;
    float jx, jy;               // the jitter the scene was drawn with, pixels (x right, y down)
    float near_m, far_m, fov_y; // the camera's planes and vertical field of view (radians)
    float dt_ms;                // time since the last upscaled frame
    int reset;                  // no usable history (a cut, a new size, the first frame)
    float sharpness;            // FSR 3.1's own sharpening (RCAS) on its output, 0..1; 0 leaves the pass out
    uint64_t fence;             // the submission's timeline value (VkExec.fence)
} Fsr3Frame;

// Readies FSR 3.1 for scenes of up to ow x oh upscaled to that size. 1: it is ready; 0: it is still being made, on a thread
// of its own, as compiling its shaders would hold up the game; -1: it failed (logged) and stays off for the run.
int fsr3_open(uint32_t ow, uint32_t oh);
// Records FSR 3.1 into cb (every image in VK_IMAGE_LAYOUT_GENERAL, left so; no render pass open; recorder drained by the
// caller). f->ow x f->oh is the opened size. 0 when it failed (logged; FSR 3.1 stays off for the run).
int fsr3_dispatch(VkCommandBuffer cb, const Fsr3Frame *f);
// Frees its memory once the GPU is done with the last dispatch, until then it does nothing: call it again while something
// else upscales. fsr3_open makes it again.
void fsr3_close(void);
void fsr3_release(void);   // before the device goes away; harmless when nothing was made

#ifdef __cplusplus
}
#endif
