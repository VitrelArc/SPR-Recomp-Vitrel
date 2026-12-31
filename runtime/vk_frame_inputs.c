// The inputs of the temporal passes (vk_frame_inputs.h): scene depth, motion vectors, the picture before the HUD
// and the camera of each of the game's frames. Splatoon Raiders only.
//
// How a frame of Raiders ends (frame dumps, title screen, camp and raids):
//   1. the 3D passes draw into an r11g11b10f target with a d32f depth buffer of the same size. Their draws read the
//      camera as vertex constant bank c3, 0x3040 bytes, one matrix row per vec4: rows 0-2 the view (3x4), 3-6 the
//      view-projection, 7-10 the projection (OpenGL-style depth, not reversed), 14 the near and far planes, 18 the
//      render size. The first eleven are laid out as in Bananza's block (vk_dlss.c). Shadow maps and probes read blocks of
//      the same size, whose render size does not match the depth buffer drawn into or which have another depth buffer;
//   2. the tone map draws into an rgb10a2 target, with the scene's depth buffer still attached;
//   3. below the output size, the game's upscaler writes an rgb10a2 image of the output size;
//   4. the HUD is drawn onto that image, without a depth buffer;
//   5. it is drawn into the window texture, an sRGB target: the rgb10a2 values are linear.
// So the depth and camera are noted at the 3D draws (vk_frame_inputs_draw), and when the pass after the tone map's begins
// (vk_frame_inputs_pass) a compute pass copies the depth and makes the camera's motion vectors, over which
// vk_object_motion.c draws those of the meshes that moved (TOTK_OBJECT_MOTION). The picture is copied when a pass
// without depth begins on it, or the window texture's pass when a frame has no HUD. All of it goes into the game's own
// command buffer.
#include "vk_frame_inputs.h"

#include <math.h>
#include <string.h>

#include "cfg.h"
#include "frame_motion_spv.h"
#include "gfx.h"
#include "host.h"
#include "picture_pq_spv.h"
#include "platform/platform.h"
#include "vk_exec.h"
#include "vk_object_motion.h"
#include "vk_upscale.h"

#define CAM_BLOCK 0x3040u
#define CAM_ROWS 19
#define PICTURE VK_FORMAT_A2B10G10R10_UNORM_PACK32        // the tone-mapped picture, linear
#define PICTURE_HDR VK_FORMAT_B10G11R11_UFLOAT_PACK32     // ... in the game's HDR mode, where it goes above 1
#define WINDOW_HDR VK_FORMAT_A2B10G10R10_UNORM_PACK32     // the window texture in that mode: Rec. 2020 PQ

typedef struct { VkImage image; VmaAllocation alloc; VkImageView view; } Img;

// One frame's images: one recorded into, one that waits with its present job, one the present thread reads.
enum { SLOTS = 3 };
typedef struct {
    int taken;                  // between vk_frame_inputs_take and _done: left alone
    int made;                   // depth and motion were recorded for `frame`
    uint64_t frame;             // 0: none yet
    Img depth, motion, hudless;
    uint32_t w, h, pw, ph;      // the sizes of depth and motion, and of hudless; 0: not made
    int phdr;                   // hudless is PQ, for the game's HDR mode
    VkFrameInputs in;
} Slot;

static PlatMutex lk = PLAT_MUTEX_INIT;   // slot[], against the present thread
static Slot slot[SLOTS];
static int want;                         // VK_INPUTS_*
int vk_frame_inputs_on;                  // wanted, or images are still to be freed: the replay's hooks run

// The replay thread's own.
typedef struct { int ok; VkDescriptorSetLayout dsl; VkPipelineLayout pl; VkPipeline pipe; VkSampler samp; } Pass;
static Pass M = {.ok = -1}, Q = {.ok = -1};   // depth and motion; the HDR picture before the HUD
static struct {
    uint64_t frame;             // the frame it was noted in; 0: none
    VkTexImage z;               // the depth image's fields vk_exec_target_view reads (a copy: the texture's own may go)
    VkFormat zfmt;
    VkImage color;              // the image that pass drew the scene into, NULL when it is gone
    VkTexImage ctex;            // its fields, as z
    uint32_t level, layer;
    float cam[CAM_ROWS * 4];
    float jit[2];               // the offset its draws get (vk_upscale.h)
} scene;
static struct {
    int tone;                   // the last pass drew the picture with the scene's depth attached
    int waits;                  // the picture is complete but for the HUD
    uint64_t in_place;          // the frame whose picture was taken from the scene's own image
    uint64_t done;              // the frame whose picture was taken from an image of its own
    VkImage image;              // the picture; w x h
    uint32_t w, h;
    VkTexImage tex;             // its fields vk_exec_target_view reads (a copy, as scene.z)
    VkTexImage tone_tex;        // the tone mapping's image, which the picture was before an upscaler; gone when image is 0
    uint64_t upscaled;          // the frame an upscaler of vk_upscale.c made the picture of
} pic;
static int objects;                      // TOTK_OBJECT_MOTION, as of the frame being recorded
static struct { uint64_t frame; uint32_t w, h; double vp[16]; float view[12]; } last;   // the last frame with motion vectors

// The frame being recorded: its present raises the counter.
static uint64_t this_frame(void) { return __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED) + 1; }

void vk_frame_inputs_want(int who, int on) {
    if (on) __atomic_fetch_or(&want, who, __ATOMIC_RELAXED);
    else __atomic_fetch_and(&want, ~who, __ATOMIC_RELAXED);
    if (on) __atomic_store_n(&vk_frame_inputs_on, 1, __ATOMIC_RELAXED);
}

int vk_frame_inputs_take(uint64_t frame, VkFrameInputs *out) {
    int got = 0;
    plat_mutex_lock(&lk);
    for (int i = 0; i < SLOTS && !got; i++)
        if (slot[i].made && slot[i].frame == frame) slot[i].taken = 1, *out = slot[i].in, got = 1;
    plat_mutex_unlock(&lk);
    return got;
}

void vk_frame_inputs_done(uint64_t frame) {
    plat_mutex_lock(&lk);
    for (int i = 0; i < SLOTS; i++)
        if (slot[i].taken && slot[i].frame == frame) slot[i].taken = 0;
    plat_mutex_unlock(&lk);
}

// ---- images

// The present thread's commands may still read them, and a view goes before its image: both wait for this submission.
static void drop(Img *i) {
    if (i->view) vk_defer_view(i->view);
    if (i->image) vk_defer_image(i->image, i->alloc);
    *i = (Img){0};
}

static void drop_slot(Slot *s) {
    drop(&s->depth), drop(&s->motion), drop(&s->hudless);
    s->w = s->h = s->pw = s->ph = 0;
    s->made = 0;
}

// fmt: the image's format, view_fmt: the format of its view, which differs for the sRGB one. The new image goes to GENERAL
// and stays there.
static int make(VkCommandBuffer cb, Img *i, VkFormat fmt, VkFormat view_fmt, uint32_t w, uint32_t h, VkImageUsageFlags usage) {
    VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = fmt,
                            .flags = fmt != view_fmt ? VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT : 0, .extent = {w, h, 1},
                            .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
                            .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = usage};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    if (vmaCreateImage(vk_ctx()->vma, &ci, &ai, &i->image, &i->alloc, NULL) != VK_SUCCESS) {
        i->image = VK_NULL_HANDLE;
        return 0;
    }
    const VkImageSubresourceRange rg = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VkImageViewCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = i->image,
                                .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = view_fmt, .subresourceRange = rg};
    if (vkCreateImageView(vk_ctx()->device, &vi, NULL, &i->view) != VK_SUCCESS) {
        i->view = VK_NULL_HANDLE;
        drop(i);
        return 0;
    }
    VkImageMemoryBarrier2 b = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
                               .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                               .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                               .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT,
                               .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                               .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                               .image = i->image, .subresourceRange = rg};
    VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &b};
    vkCmdPipelineBarrier2(cb, &di);
    return 1;
}

static VkInputImage input(const Img *i, VkFormat fmt, VkImageUsageFlags usage, uint32_t w, uint32_t h) {
    return (VkInputImage){i->image, i->view, fmt, usage, w, h};
}

// ---- the compute passes

// A pass over one sampled image (binding 0) and `out` storage images (the next ones), with `push` bytes of constants.
static int pass_init(Pass *p, const uint32_t *code, size_t size, uint32_t out, uint32_t push, const char *missing) {
    if (p->ok >= 0) return p->ok;
    p->ok = 0;
    VkDevice d = vk_ctx()->device;
    VkDescriptorSetLayoutBinding b[3] = {
        {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
        {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
        {2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL}};
    VkDescriptorSetLayoutCreateInfo dci = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
                                           .flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR,
                                           .bindingCount = 1 + out, .pBindings = b};
    VkPushConstantRange pr = {VK_SHADER_STAGE_COMPUTE_BIT, 0, push};
    VkSamplerCreateInfo si = {.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
                              .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                              .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                              .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE};   // nearest filters: 0
    VkShaderModuleCreateInfo mi = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = size,
                                   .pCode = code};
    VkShaderModule m = VK_NULL_HANDLE;
    if (!vk_pipeline_push_fn() || vkCreateDescriptorSetLayout(d, &dci, NULL, &p->dsl) != VK_SUCCESS) goto fail;
    VkPipelineLayoutCreateInfo li = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1,
                                     .pSetLayouts = &p->dsl, .pushConstantRangeCount = 1, .pPushConstantRanges = &pr};
    if (vkCreatePipelineLayout(d, &li, NULL, &p->pl) != VK_SUCCESS || vkCreateSampler(d, &si, NULL, &p->samp) != VK_SUCCESS ||
        vkCreateShaderModule(d, &mi, NULL, &m) != VK_SUCCESS)
        goto fail;
    VkComputePipelineCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
                                      .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                                                .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = m, .pName = "main"},
                                      .layout = p->pl};
    VkResult r = vkCreateComputePipelines(d, VK_NULL_HANDLE, 1, &ci, NULL, &p->pipe);
    vkDestroyShaderModule(d, m, NULL);
    if (r != VK_SUCCESS) goto fail;
    return p->ok = 1;
fail:
    rt_log("inputs: a compute pass could not be set up: no %s for the temporal passes", missing);
    return 0;
}

static int motion_init(void) {
    return pass_init(&M, frame_motion_spv, sizeof frame_motion_spv, 2, 80, "depth, motion or HUD-free picture");
}

static void pass_free(VkCtx *c, Pass *p) {
    if (p->pipe) vkDestroyPipeline(c->device, p->pipe, NULL);
    if (p->pl) vkDestroyPipelineLayout(c->device, p->pl, NULL);
    if (p->dsl) vkDestroyDescriptorSetLayout(c->device, p->dsl, NULL);
    if (p->samp) vkDestroySampler(c->device, p->samp, NULL);
    *p = (Pass){.ok = -1};
}

// Inverse of a row-major 4x4 matrix (Gauss-Jordan with partial pivoting, as vk_dlss.c inv4); 0 when singular. In double:
// with world coordinates in the hundreds and a far plane at 2000 a float inverse is off by a fraction of a pixel.
static int inv4(const double m[16], double o[16]) {
    double a[4][8];
    for (int r = 0; r < 4; r++)
        for (int k = 0; k < 8; k++) a[r][k] = k < 4 ? m[r * 4 + k] : (k - 4 == r);
    for (int c = 0; c < 4; c++) {
        int piv = c;
        for (int r = c + 1; r < 4; r++)
            if (fabs(a[r][c]) > fabs(a[piv][c])) piv = r;
        if (fabs(a[piv][c]) < 1e-300) return 0;
        for (int k = 0; k < 8; k++) { double t = a[c][k]; a[c][k] = a[piv][k]; a[piv][k] = t; }
        double dv = a[c][c];
        for (int k = 0; k < 8; k++) a[c][k] /= dv;
        for (int r = 0; r < 4; r++)
            if (r != c) {
                double f = a[r][c];
                for (int k = 0; k < 8; k++) a[r][k] -= f * a[c][k];
            }
    }
    for (int r = 0; r < 4; r++)
        for (int k = 0; k < 4; k++) o[r * 4 + k] = a[r][k + 4];
    return 1;
}

static void camera_pos(const float v[12], double p[3]) {   // -R^T t of the view matrix [R | t]
    for (int i = 0; i < 3; i++) p[i] = -((double)v[i] * v[3] + (double)v[4 + i] * v[7] + (double)v[8 + i] * v[11]);
}

// A camera cut: more than 10 units or about 25 degrees since the last frame, where the history shows another place.
// ponytail: fixed thresholds; make them follow the frame time if fast camera moves at low frame rates reset too often.
static int camera_cut(const float v[12], const float p[12]) {
    double a[3], b[3], d = 0, f = 0;
    camera_pos(v, a), camera_pos(p, b);
    for (int i = 0; i < 3; i++) d += (a[i] - b[i]) * (a[i] - b[i]), f += (double)v[8 + i] * p[8 + i];
    return d > 100.0 || f < 0.9;
}

// This frame's slot, made for its first pass: a free one, else the oldest that is not being read. NULL: none.
static Slot *slot_for(uint64_t frame) {
    Slot *s = NULL;
    for (int i = 0; i < SLOTS; i++) {
        if (slot[i].frame == frame) return slot[i].taken ? NULL : &slot[i];
        if (!slot[i].taken && (!s || slot[i].frame < s->frame)) s = &slot[i];
    }
    return s;
}

// A log line every 1800 frames with inputs, and at the first.
static void stats(int reset, int picture) {
    static uint64_t n, resets, bare;
    static float lw, lh;
    n++, resets += (uint64_t)reset, bare += !picture;
    if (n == 1 || n % 1800 == 0 || lw != scene.cam[72] || lh != scene.cam[73])
        rt_log("inputs: %llu frames with depth and motion at %.0fx%.0f, %llu resets, %llu without a HUD-free picture",
               (unsigned long long)n, scene.cam[72], scene.cam[73], (unsigned long long)resets, (unsigned long long)bare);
    lw = scene.cam[72], lh = scene.cam[73];
}

// The depth copy and motion vectors of the noted scene into this frame's slot. Outside a pass. lk held.
static void record_motion(VkExec *ex, uint64_t frame) {
    static int had_picture = 1;   // of the frame before, for the log
    uint32_t w = scene.z.width, h = scene.z.height;
    Slot *s = slot_for(frame);
    if (!s || (s->frame == frame && s->made) || !motion_init()) return;
    if (s->frame) had_picture = s->in.hudless.image != VK_NULL_HANDLE || !(want & VK_INPUTS_FRAMEGEN);
    vk_exec_barrier(ex);   // the depth buffer in GENERAL, its writes visible, and earlier reads of the slot's images done
    s->frame = frame, s->made = 0;
    const VkImageUsageFlags use = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    const VkImageUsageFlags muse = use | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;   // vk_object_motion.c draws into it
    if (s->w != w || s->h != h) {
        drop(&s->depth), drop(&s->motion);
        s->w = s->h = 0;
        if (!make(ex->cb, &s->depth, VK_FORMAT_R32_SFLOAT, VK_FORMAT_R32_SFLOAT, w, h, use) ||
            !make(ex->cb, &s->motion, VK_FORMAT_R16G16_SFLOAT, VK_FORMAT_R16G16_SFLOAT, w, h, muse)) {
            static int said;
            if (!said++) rt_log("inputs: the %ux%u depth and motion images could not be made", w, h);
            return;
        }
        s->w = w, s->h = h;
    }
    double vp[16], ci[16], m[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};   // no history: no motion
    for (int i = 0; i < 16; i++) vp[i] = scene.cam[12 + i];
    int reset = last.frame + 1 != frame || last.w != w || last.h != h || camera_cut(scene.cam, last.view) || !inv4(vp, ci);
    for (int r = 0; r < 4 && !reset; r++)
        for (int k = 0; k < 4; k++) {
            m[r * 4 + k] = 0;
            for (int i = 0; i < 4; i++) m[r * 4 + k] += last.vp[r * 4 + i] * ci[i * 4 + k];
        }
    double was[16];
    memcpy(was, last.vp, sizeof was);
    last.frame = frame, last.w = w, last.h = h;
    memcpy(last.vp, vp, sizeof vp);
    memcpy(last.view, scene.cam, sizeof last.view);

    float pc[20] = {0};
    for (int r = 0; r < 4; r++)
        for (int c = 0; c < 4; c++) pc[c * 4 + r] = (float)m[r * 4 + c];   // GLSL mat4: column-major
    pc[16] = (float)w, pc[17] = (float)h, pc[18] = scene.jit[0], pc[19] = scene.jit[1];
    VkImageView zv = vk_exec_target_view(&scene.z, scene.zfmt, VK_IMAGE_VIEW_TYPE_2D, VK_IMAGE_ASPECT_DEPTH_BIT, scene.level,
                                         scene.layer, 1, 0);
    VkDescriptorImageInfo ii[3] = {{M.samp, zv, VK_IMAGE_LAYOUT_GENERAL},
                                   {VK_NULL_HANDLE, s->motion.view, VK_IMAGE_LAYOUT_GENERAL},
                                   {VK_NULL_HANDLE, s->depth.view, VK_IMAGE_LAYOUT_GENERAL}};
    VkWriteDescriptorSet wr[3];
    for (uint32_t i = 0; i < 3; i++)
        wr[i] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = i, .descriptorCount = 1,
                                       .descriptorType = i ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE
                                                           : VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                                       .pImageInfo = &ii[i]};
    vkCmdBindPipeline(ex->cb, VK_PIPELINE_BIND_POINT_COMPUTE, M.pipe);
    rec_push(vk_pipeline_push_fn(), ex->cb, VK_PIPELINE_BIND_POINT_COMPUTE, M.pl, 0, 3, wr);
    vkCmdPushConstants(ex->cb, M.pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, pc);
    vkCmdDispatch(ex->cb, (w + 7) / 8, (h + 7) / 8, 1);
    ex->recorded++;
    if (objects)
        vk_object_motion_record(ex, frame, &(VkObjectMotionPass){.motion = s->motion.view, .depth = zv, .nearest = M.samp, .w = w,
                                .h = h, .near_z = scene.cam[56], .far_z = scene.cam[57],
                                .jitter = {scene.jit[0], scene.jit[1]}, .vp = vp, .last_vp = was}, !reset);
    vk_exec_draw_new_cb();   // the game's next draws and dispatches bind their own state again
    ex->dirty = VK_EXEC_DIRTY_ALL;

    VkFrameInputs *in = &s->in;
    *in = (VkFrameInputs){.frame = frame, .depth = input(&s->depth, VK_FORMAT_R32_SFLOAT, use, w, h),
                          .motion = input(&s->motion, VK_FORMAT_R16G16_SFLOAT, muse, w, h),
                          .near_z = scene.cam[56], .far_z = scene.cam[57],
                          .jitter = {scene.jit[0], scene.jit[1]}, .fov_y = 2.0f * atanf(1.0f / scene.cam[33]), .reset = reset};
    double pos[3];
    camera_pos(scene.cam, pos);
    for (int i = 0; i < 3; i++) {
        in->pos[i] = (float)pos[i];
        in->right[i] = scene.cam[i], in->up[i] = scene.cam[4 + i];
        in->forward[i] = -scene.cam[8 + i];   // the view looks along its -z
    }
    s->made = 1;
    stats(reset, had_picture);
}

// The same for the game's HDR mode, whose last pass writes PQ: picture_pq.comp does what that pass does.
static void record_picture_hdr(VkExec *ex, Slot *s) {
    if (!pass_init(&Q, picture_pq_spv, sizeof picture_pq_spv, 1, 16, "HUD-free HDR picture")) return;
    vk_exec_barrier(ex);
    const VkImageUsageFlags use = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    if (s->pw != pic.w || s->ph != pic.h || !s->phdr) {
        drop(&s->hudless);
        s->pw = s->ph = 0;
        if (!make(ex->cb, &s->hudless, WINDOW_HDR, WINDOW_HDR, pic.w, pic.h, use)) return;
        s->pw = pic.w, s->ph = pic.h, s->phdr = 1;
    }
    VkImageView v = vk_exec_target_view(&pic.tex, PICTURE_HDR, VK_IMAGE_VIEW_TYPE_2D, VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1, 0);
    VkDescriptorImageInfo ii[2] = {{Q.samp, v, VK_IMAGE_LAYOUT_GENERAL}, {VK_NULL_HANDLE, s->hudless.view, VK_IMAGE_LAYOUT_GENERAL}};
    VkWriteDescriptorSet wr[2];
    for (uint32_t i = 0; i < 2; i++)
        wr[i] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = i, .descriptorCount = 1,
                                       .descriptorType = i ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE
                                                           : VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                                       .pImageInfo = &ii[i]};
    const float pc[4] = {(float)pic.w, (float)pic.h, (float)cfg_double("TOTK_HDR_GAME_NITS")};   // what ov_gfx.c tells the game
    vkCmdBindPipeline(ex->cb, VK_PIPELINE_BIND_POINT_COMPUTE, Q.pipe);
    rec_push(vk_pipeline_push_fn(), ex->cb, VK_PIPELINE_BIND_POINT_COMPUTE, Q.pl, 0, 2, wr);
    vkCmdPushConstants(ex->cb, Q.pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, pc);
    vkCmdDispatch(ex->cb, (pic.w + 7) / 8, (pic.h + 7) / 8, 1);
    ex->recorded++;
    vk_exec_draw_new_cb();   // the game's next draws and dispatches bind their own state again
    ex->dirty = VK_EXEC_DIRTY_ALL;
    s->in.hudless = input(&s->hudless, WINDOW_HDR, use, pic.w, pic.h);
}

// The picture, as it is before the HUD's first pass, into this frame's slot. The blit into an sRGB image encodes it as the
// game's last pass does. Outside a pass. lk held.
static void record_picture(VkExec *ex, uint64_t frame) {
    static int ok = -1;
    if (ok < 0) {
        VkFormatProperties a, b;
        vkGetPhysicalDeviceFormatProperties(vk_ctx()->phys, PICTURE, &a);
        vkGetPhysicalDeviceFormatProperties(vk_ctx()->phys, VK_FORMAT_R8G8B8A8_SRGB, &b);
        ok = (a.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_SRC_BIT) &&
             (b.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_DST_BIT);
        if (!ok) rt_log("inputs: this GPU cannot convert the picture before the HUD: the temporal passes go without it");
    }
    Slot *s = slot_for(frame);
    if (!s || s->frame != frame || !s->made) return;
    if (pic.tex.format == PICTURE_HDR) {
        record_picture_hdr(ex, s);
        return;
    }
    if (!ok) return;
    vk_exec_barrier(ex);
    const VkImageUsageFlags use = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    int w = (int)pic.w, h = (int)pic.h;
    if (s->pw != pic.w || s->ph != pic.h || s->phdr) {
        drop(&s->hudless);
        s->pw = s->ph = 0;
        if (!make(ex->cb, &s->hudless, VK_FORMAT_R8G8B8A8_SRGB, VK_FORMAT_R8G8B8A8_UNORM, pic.w, pic.h, use)) return;
        s->pw = pic.w, s->ph = pic.h, s->phdr = 0;
    }
    VkImageBlit r = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .srcOffsets = {{0, 0, 0}, {w, h, 1}},
                     .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .dstOffsets = {{0, 0, 0}, {w, h, 1}}};
    vkCmdBlitImage(ex->cb, pic.image, VK_IMAGE_LAYOUT_GENERAL, s->hudless.image, VK_IMAGE_LAYOUT_GENERAL, 1, &r, VK_FILTER_NEAREST);
    ex->recorded++;
    s->in.hudless = input(&s->hudless, VK_FORMAT_R8G8B8A8_UNORM, use, pic.w, pic.h);
}

// ---- the replay's hooks (vk_exec.h)

void vk_frame_inputs_draw(const VkExec *ex) {
    const VkExecTarget *z = &ex->depth;
    const p_bind_buf *b = &ex->ubo[0][0];   // vertex bank c3: the replay keeps the user banks from c3 on
    uint64_t frame = this_frame();
    if (scene.frame == frame && scene.z.image == z->image) return;   // the pass's first camera stands
    if (b->size != CAM_BLOCK || !b->addr || !z->img || z->img->image != z->image || z->is3d || z->samples > 1 ||
        z->layers != 1 || ex->pass_ncolor < 1 || !ex->color[0].image || !(z->aspect & VK_IMAGE_ASPECT_DEPTH_BIT) ||
        !(z->img->usage & VK_IMAGE_USAGE_SAMPLED_BIT))
        return;
    // The block as of the submit call: the game rewrites its uniform blocks soon after it (vk_usnap.c)
    const float *c = vk_usnap_bytes(b->addr, sizeof scene.cam);
    if (!c || c[72] != (float)z->width || c[73] != (float)z->height || c[33] <= 0.0f) return;
    vk_texture_lock();   // against vk_frame_inputs_image_gone (textures are destroyed on other threads)
    memcpy(scene.cam, c, sizeof scene.cam);
    scene.z = *z->img;
    scene.z.width = z->width, scene.z.height = z->height;   // of the level drawn
    scene.color = ex->color[0].img && ex->color[0].img->image == ex->color[0].image ? ex->color[0].image : VK_NULL_HANDLE;
    if (scene.color) scene.ctex = *ex->color[0].img, scene.ctex.width = ex->color[0].width, scene.ctex.height = ex->color[0].height;
    scene.zfmt = z->format, scene.level = z->level, scene.layer = z->base_layer;
    scene.frame = frame;
    vk_texture_unlock();
    vk_upscale_jitter(frame, z->image, z->width, z->height, scene.jit);
}

// Everything that is tested against the scene's depth moves with it, light volumes and particles included. The passes over
// the whole screen that test nothing, the tone mapping above all, read the moved picture and stay.
//
// The draws before the frame's first camera are moved too. The effects have camera blocks of their own, so
// vk_frame_inputs_draw notes nothing at them, and at some views the game draws ink splashes first in the depth pass. Left
// in place there and moved in the color pass, they failed its depth test (EQUAL) and stayed as black as the cleared
// target. vk_upscale_jitter knows the depth it last worked with and gives one offset all frame.
void vk_frame_inputs_jitter(const VkExec *ex, const VkPipeState *s, float j[2]) {
    j[0] = j[1] = 0;
    if (!s->ds.dt) return;
    const uint64_t frame = this_frame();
    if (scene.frame != frame) vk_upscale_jitter(frame, ex->depth.image, ex->depth.width, ex->depth.height, j);
    else if (ex->depth.image == scene.z.image) j[0] = scene.jit[0], j[1] = scene.jit[1];
}

void vk_frame_inputs_object(const VkExec *ex, const VkPipeState *s, const VkVertexSource *v) {
    uint64_t frame = this_frame();
    if (objects && scene.frame == frame && scene.z.image == ex->depth.image) vk_object_motion_draw(ex, frame, s, v);
}

// The setting, once per frame: a frame is noted whole or not at all. The matrices are read from the snapshot's CPU copy.
static void set_objects(int on) {
    if (objects == on) return;
    objects = on;
    vk_usnap_keep_cpu_copy(on);
}

void vk_frame_inputs_upscaled(const VkTexImage *out) {
    if ((pic.tone || pic.waits) && (out->format == PICTURE || out->format == PICTURE_HDR))
        pic.image = out->image, pic.w = out->width, pic.h = out->height, pic.tex = *out;
}

// This frame's inputs, for the replay thread itself.
static int inputs_of(uint64_t frame, VkFrameInputs *in) {
    int got = 0;
    plat_mutex_lock(&lk);
    for (int i = 0; i < SLOTS && !got; i++)
        if (slot[i].made && slot[i].frame == frame) *in = slot[i].in, got = 1;
    plat_mutex_unlock(&lk);
    return got;
}

int vk_frame_inputs_upscale(VkExec *ex, const VkTexImage *out) {
    if (!(__atomic_load_n(&want, __ATOMIC_RELAXED) & VK_INPUTS_UPSCALER)) return 0;
    const uint64_t frame = this_frame();
    VkFrameInputs in;
    vk_texture_lock();
    if (pic.tone && scene.frame == frame) {   // no pass between the tone mapping's and this
        pic.tone = 0, pic.waits = 1;
        plat_mutex_lock(&lk);
        record_motion(ex, frame);
        plat_mutex_unlock(&lk);
    }
    vk_texture_unlock();
    if (!pic.waits || !pic.image || scene.frame != frame || !inputs_of(frame, &in)) return 0;
    if (!vk_upscale_record(ex, &in, scene.z.image, &pic.tone_tex, out)) return 0;
    pic.upscaled = frame;
    return 1;
}

// With the scene at the output's size the game has no upscaler to replace: the picture is worked on where it is, before
// the HUD comes onto it.
static void upscale_in_place(VkExec *ex, uint64_t frame) {
    VkFrameInputs in;
    if (!(__atomic_load_n(&want, __ATOMIC_RELAXED) & VK_INPUTS_UPSCALER) || pic.upscaled == frame || !pic.image ||
        pic.w != scene.z.width || pic.h != scene.z.height || !inputs_of(frame, &in))
        return;
    const VkTexImage t = pic.tex;
    if (vk_upscale_record(ex, &in, scene.z.image, &t, &t)) pic.upscaled = frame;
}

void vk_frame_inputs_pass(VkExec *ex) {
    if (!__atomic_load_n(&want, __ATOMIC_RELAXED)) {   // nobody asks any more: hand the images back, then stay away
        int left = 0;
        plat_mutex_lock(&lk);
        for (int i = 0; i < SLOTS; i++)
            if (slot[i].taken) left = 1;
            else drop_slot(&slot[i]);
        plat_mutex_unlock(&lk);
        set_objects(0), vk_sampler_sharpen(0);
        memset(&scene, 0, sizeof scene), memset(&pic, 0, sizeof pic), memset(&last, 0, sizeof last);
        if (!left) {
            __atomic_store_n(&vk_frame_inputs_on, 0, __ATOMIC_RELAXED);
            if (__atomic_load_n(&want, __ATOMIC_RELAXED)) __atomic_store_n(&vk_frame_inputs_on, 1, __ATOMIC_RELAXED);
        }
        return;
    }
    const VkExecTarget *c = &ex->color[0];
    uint64_t frame = this_frame();
    static uint64_t asked;
    // An upscaler's history smears everything whose motion it does not know, so there the motion of objects is not a choice.
    if (asked != frame) asked = frame, set_objects((want & VK_INPUTS_UPSCALER) || cfg_bool("TOTK_OBJECT_MOTION"));
    int one = ex->pass_ncolor == 1 && c->image && c->img && c->img->image == c->image;
    // The tone mapping. In HDR the picture has the format of the scene itself, but it is another image.
    int hdr = one && c->format == PICTURE_HDR && scene.color && c->image != scene.color && hdr_native_on();
    int tone = one && (c->format == PICTURE || hdr) && ex->depth.image && scene.frame == frame && ex->depth.image == scene.z.image;
    int ends = 0;   // the picture is complete, this pass draws the HUD onto it
    vk_texture_lock();   // the noted images stay while their use is recorded; their destruction then waits for the submission
    plat_mutex_lock(&lk);
    if (pic.tone && !tone) {
        pic.tone = 0;
        if (scene.frame == frame) record_motion(ex, frame), pic.waits = 1;
    }
    // The HUD's first pass on the picture, or in a frame without a HUD (fades, cuts) the window texture's
    int window = c->format == VK_FORMAT_R8G8B8A8_SRGB || (c->format == WINDOW_HDR && pic.tex.format == PICTURE_HDR);
    if (pic.waits && one && !ex->depth.image && (c->image == pic.image || window)) {
        pic.waits = 0, pic.done = frame;
        ends = 1;
    }
    // In HDR with the scene drawn at the output's size (RAIDERS_3D = full) the tone mapping works on the scene's own image:
    // the scene ends at the first pass on it without depth, the HUD, or at the window texture's. Should the scene go on
    // after such a pass, the next one takes the picture again.
    if (scene.frame == frame && scene.color && scene.ctex.format == PICTURE_HDR && hdr_native_on() && !pic.tone && !pic.waits) {
        if (one && ex->depth.image == scene.z.image && c->image == scene.color) {
            if (pic.in_place == frame) pic.in_place = 0;
        } else if (one && !ex->depth.image && pic.in_place != frame && pic.done != frame &&
                   (c->image == scene.color || (c->format == WINDOW_HDR && c->width >= scene.z.width))) {
            pic.in_place = frame;
            pic.image = scene.color, pic.tex = scene.ctex, pic.w = scene.ctex.width, pic.h = scene.ctex.height;
            record_motion(ex, frame);
            ends = 1;
        }
    }
    plat_mutex_unlock(&lk);
    vk_texture_unlock();
    if (ends) {
        upscale_in_place(ex, frame);
        if (__atomic_load_n(&want, __ATOMIC_RELAXED) & VK_INPUTS_FRAMEGEN) {   // only it compares pictures without the HUD
            vk_texture_lock();
            plat_mutex_lock(&lk);
            if (pic.image) record_picture(ex, frame);
            plat_mutex_unlock(&lk);
            vk_texture_unlock();
        }
    }
    if (tone && !pic.tone) {
        pic.tone = 1, pic.waits = 0;
        pic.image = c->image, pic.w = c->width, pic.h = c->height, pic.tex = *c->img;
        pic.tone_tex = pic.tex, pic.tone_tex.width = pic.w, pic.tone_tex.height = pic.h;
    }
}

void vk_frame_inputs_image_gone(VkImage image) {
    if (image == scene.color) scene.color = VK_NULL_HANDLE;
    if (image == scene.z.image) scene.frame = 0, scene.z.image = VK_NULL_HANDLE;
    if (image == pic.image || image == pic.tone_tex.image) pic.tone = pic.waits = 0, pic.image = VK_NULL_HANDLE;
}

void vk_frame_inputs_release(void) {
    VkCtx *c = vk_ctx();
    if (!c) return;
    vk_upscale_release();
    vk_object_motion_release();
    for (int i = 0; i < SLOTS; i++) {
        Img *all[] = {&slot[i].depth, &slot[i].motion, &slot[i].hudless};
        for (int k = 0; k < 3; k++) {
            if (all[k]->view) vkDestroyImageView(c->device, all[k]->view, NULL);
            if (all[k]->image) vmaDestroyImage(c->vma, all[k]->image, all[k]->alloc);
        }
    }
    pass_free(c, &M), pass_free(c, &Q);
    memset(slot, 0, sizeof slot);
    memset(&scene, 0, sizeof scene), memset(&pic, 0, sizeof pic), memset(&last, 0, sizeof last);
}
