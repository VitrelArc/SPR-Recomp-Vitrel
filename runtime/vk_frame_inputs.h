#pragma once
// What a temporal pass needs to know of one of the game's frames, made by the runtime because the game has none of it to
// hand over: its scene depth, motion vectors, the picture before the HUD, and the camera. Used by the FSR frame
// generation (vk_ffx.c) and the upscalers (vk_upscale.c). Bananza's DLSS path (vk_dlss.c) still makes its own.
#include <stdint.h>

#include "vk.h"

typedef struct {
    VkImage image;              // GENERAL layout, one level, one layer
    VkImageView view;
    VkFormat format;
    VkImageUsageFlags usage;    // the usage the image was made with
    uint32_t w, h;
} VkInputImage;

typedef struct {
    uint64_t frame;             // the game's frame these belong to: the one its present job names
    VkInputImage depth;         // R32_SFLOAT, render size: the depth buffer's values (0 near, 1 far, finite far plane)
    VkInputImage motion;        // R16G16_SFLOAT, render size: where a pixel was a frame ago minus where it is, in render
                                // pixels, y down, without jitter. The camera's motion, and with TOTK_OBJECT_MOTION that
                                // of the solid meshes too (vk_object_motion.h). Everything else that moves on its own,
                                // effects above all, carries the vector of a still surface at its depth.
    VkInputImage hudless;       // R8G8B8A8_UNORM holding sRGB-encoded colour, the size and encoding of the presented
                                // crop, before the HUD was drawn (the image itself is a mutable sRGB one, so views name the
                                // format), or in the game's own HDR mode A2B10G10R10_UNORM holding Rec. 2020 PQ;
                                // image is VK_NULL_HANDLE when the frame had none
    float jitter[2];            // the offset this frame's scene was drawn with, render pixels, x right, y down (0 0: none)
    float pos[3], right[3], up[3], forward[3];   // the camera in world space, unit vectors
    float near_z, far_z;        // the planes, world units
    float fov_y;                // vertical, radians
    int reset;                  // nothing before this frame may be reused: the first one, a camera cut, a new size
} VkFrameInputs;

// Who wants inputs. While nobody does, nothing is recorded for them. Any thread; takes effect with the next frame the game
// records.
enum { VK_INPUTS_FRAMEGEN = 1, VK_INPUTS_UPSCALER = 2 };
void vk_frame_inputs_want(int who, int on);

// The inputs of that frame, for the present thread: 1 and *out, or 0 when the frame has none (not wanted when it was
// recorded, a menu or a loading screen without a 3D scene, a failure). Everything that writes them was submitted to
// c->gfx_queue before this returns. The images stay unwritten until vk_frame_inputs_done, which the caller calls once
// after submitting the commands that read them, to the same queue. The reader puts its own barriers: a full one
// before its first read, and none is needed after its last.
int vk_frame_inputs_take(uint64_t frame, VkFrameInputs *out);
void vk_frame_inputs_done(uint64_t frame);

void vk_frame_inputs_release(void);   // device idle, before it goes away
