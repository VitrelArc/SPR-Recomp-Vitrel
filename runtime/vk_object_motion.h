#pragma once
// The motion vectors of what moves by itself (characters, weapons, wheels), drawn over the camera's in vk_frame_inputs.c's
// motion image. Splatoon Raiders only; replay thread only.
#include <stdint.h>

#include "vk.h"
#include "vk_exec.h"

// A draw into the scene's depth, just recorded: with depth writes on, into the depth buffer whose camera is noted.
void vk_object_motion_draw(const VkExec *ex, uint64_t frame, const VkPipeState *s, const VkVertexSource *v);

typedef struct {
    VkImageView motion;         // R16G16_SFLOAT in GENERAL, with the camera's motion in it, colour attachment usage
    VkImageView depth;          // the scene's depth buffer in GENERAL, its writes visible
    VkSampler nearest;
    uint32_t w, h;
    float near_z, far_z;
    float jitter[2];            // the offset the scene was drawn with (VkFrameInputs)
    const double *vp, *last_vp; // row-major view-projections of this frame and the one before
} VkObjectMotionPass;
// Draws the vectors of the frame's moving meshes. Outside a pass. The caller makes the replay bind its state again.
// draw 0: nothing is drawn (no history); the meshes are kept for the next frame all the same.
void vk_object_motion_record(VkExec *ex, uint64_t frame, const VkObjectMotionPass *p, int draw);

void vk_object_motion_release(void);   // device idle, before it goes away
