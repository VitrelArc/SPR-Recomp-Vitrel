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
#include "platform/platform.h"
#include "vk_exec.h"
#include "vk_object_motion.h"

#define CAM_BLOCK 0x3040u
#define CAM_ROWS 19
#define PICTURE VK_FORMAT_A2B10G10R10_UNORM_PACK32

typedef struct { VkImage image; VmaAllocation alloc; VkImageView view; } Img;

// One frame's images: one recorded into, one that waits with its present job, one the present thread reads.
enum { SLOTS = 3 };
typedef struct {
    int taken;                  // between vk_frame_inputs_take and _done: left alone
    int made;                   // depth and motion were recorded for `frame`
    uint64_t frame;             // 0: none yet
    Img depth, motion, hudless;
    uint32_t w, h, pw, ph;      // the sizes of depth and motion, and of hudless; 0: not made
    VkFrameInputs in;
} Slot;

static PlatMutex lk = PLAT_MUTEX_INIT;   // slot[], against the present thread
static Slot slot[SLOTS];
static int want;
int vk_frame_inputs_on;                  // wanted, or images are still to be freed: the replay's hooks run

// The replay thread's own.
static struct { int ok; VkDescriptorSetLayout dsl; VkPipelineLayout pl; VkPipeline pipe; VkSampler samp; } M = {.ok = -1};
static struct {
    uint64_t frame;             // the frame it was noted in; 0: none
    VkTexImage z;               // the depth image's fields vk_exec_target_view reads (a copy: the texture's own may go)
    VkFormat zfmt;
    uint32_t level, layer;
    float cam[CAM_ROWS * 4];
} scene;
static struct {
    int tone;                   // the last pass drew the picture with the scene's depth attached
    int waits;                  // the picture is complete but for the HUD
    VkImage image;              // the picture; w x h
    uint32_t w, h;
} pic;
static int objects;                      // TOTK_OBJECT_MOTION, as of the frame being recorded
static struct { uint64_t frame; uint32_t w, h; double vp[16]; float view[12]; } last;   // the last frame with motion vectors

// The frame being recorded: its present raises the counter.
static uint64_t this_frame(void) { return __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED) + 1; }

void vk_frame_inputs_want(int on) {
    __atomic_store_n(&want, on, __ATOMIC_RELAXED);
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

// ---- the motion pass

static int motion_init(void) {
    if (M.ok >= 0) return M.ok;
    M.ok = 0;
    VkDevice d = vk_ctx()->device;
    VkDescriptorSetLayoutBinding b[3] = {
        {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
        {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
        {2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL}};
    VkDescriptorSetLayoutCreateInfo dci = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
                                           .flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR,
                                           .bindingCount = 3, .pBindings = b};
    VkPushConstantRange pr = {VK_SHADER_STAGE_COMPUTE_BIT, 0, 80};
    VkSamplerCreateInfo si = {.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
                              .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                              .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                              .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE};   // nearest filters: 0
    VkShaderModuleCreateInfo mi = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = sizeof frame_motion_spv,
                                   .pCode = frame_motion_spv};
    VkShaderModule m = VK_NULL_HANDLE;
    if (!vk_pipeline_push_fn() || vkCreateDescriptorSetLayout(d, &dci, NULL, &M.dsl) != VK_SUCCESS) goto fail;
    VkPipelineLayoutCreateInfo li = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1,
                                     .pSetLayouts = &M.dsl, .pushConstantRangeCount = 1, .pPushConstantRanges = &pr};
    if (vkCreatePipelineLayout(d, &li, NULL, &M.pl) != VK_SUCCESS || vkCreateSampler(d, &si, NULL, &M.samp) != VK_SUCCESS ||
        vkCreateShaderModule(d, &mi, NULL, &m) != VK_SUCCESS)
        goto fail;
    VkComputePipelineCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
                                      .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                                                .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = m, .pName = "main"},
                                      .layout = M.pl};
    VkResult r = vkCreateComputePipelines(d, VK_NULL_HANDLE, 1, &ci, NULL, &M.pipe);
    vkDestroyShaderModule(d, m, NULL);
    if (r != VK_SUCCESS) goto fail;
    return M.ok = 1;
fail:
    rt_log("inputs: the motion pass could not be set up: no depth, motion or HUD-free picture for the temporal passes");
    return 0;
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
    if (s->frame) had_picture = s->in.hudless.image != VK_NULL_HANDLE;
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
    pc[16] = (float)w, pc[17] = (float)h;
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
                                .h = h, .near_z = scene.cam[56], .far_z = scene.cam[57], .vp = vp, .last_vp = was}, !reset);
    vk_exec_draw_new_cb();   // the game's next draws and dispatches bind their own state again
    ex->dirty = VK_EXEC_DIRTY_ALL;

    VkFrameInputs *in = &s->in;
    *in = (VkFrameInputs){.frame = frame, .depth = input(&s->depth, VK_FORMAT_R32_SFLOAT, use, w, h),
                          .motion = input(&s->motion, VK_FORMAT_R16G16_SFLOAT, muse, w, h),
                          .near_z = scene.cam[56], .far_z = scene.cam[57],
                          .fov_y = 2.0f * atanf(1.0f / scene.cam[33]), .reset = reset};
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
    if (!ok || !s || s->frame != frame || !s->made) return;
    vk_exec_barrier(ex);
    const VkImageUsageFlags use = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    int w = (int)pic.w, h = (int)pic.h;
    if (s->pw != pic.w || s->ph != pic.h) {
        drop(&s->hudless);
        s->pw = s->ph = 0;
        if (!make(ex->cb, &s->hudless, VK_FORMAT_R8G8B8A8_SRGB, VK_FORMAT_R8G8B8A8_UNORM, pic.w, pic.h, use)) return;
        s->pw = pic.w, s->ph = pic.h;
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
    scene.zfmt = z->format, scene.level = z->level, scene.layer = z->base_layer;
    scene.frame = frame;
    vk_texture_unlock();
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
    if ((pic.tone || pic.waits) && out->format == PICTURE) pic.image = out->image, pic.w = out->width, pic.h = out->height;
}

void vk_frame_inputs_pass(VkExec *ex) {
    if (!__atomic_load_n(&want, __ATOMIC_RELAXED)) {   // nobody asks any more: hand the images back, then stay away
        int left = 0;
        plat_mutex_lock(&lk);
        for (int i = 0; i < SLOTS; i++)
            if (slot[i].taken) left = 1;
            else drop_slot(&slot[i]);
        plat_mutex_unlock(&lk);
        set_objects(0);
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
    if (asked != frame) asked = frame, set_objects(cfg_bool("TOTK_OBJECT_MOTION"));
    int one = ex->pass_ncolor == 1 && c->image && c->img && c->img->image == c->image;
    int tone = one && c->format == PICTURE && ex->depth.image && scene.frame == frame && ex->depth.image == scene.z.image;
    vk_texture_lock();   // the noted images stay while their use is recorded; their destruction then waits for the submission
    plat_mutex_lock(&lk);
    if (pic.tone && !tone) {
        pic.tone = 0;
        if (scene.frame == frame) record_motion(ex, frame), pic.waits = 1;
    }
    // The HUD's first pass on the picture, or in a frame without a HUD (fades, cuts) the window texture's
    if (pic.waits && one && !ex->depth.image && (c->image == pic.image || c->format == VK_FORMAT_R8G8B8A8_SRGB)) {
        pic.waits = 0;
        record_picture(ex, frame);
    }
    plat_mutex_unlock(&lk);
    vk_texture_unlock();
    if (tone && !pic.tone) {
        pic.tone = 1, pic.waits = 0;
        pic.image = c->image, pic.w = c->width, pic.h = c->height;
    }
}

void vk_frame_inputs_image_gone(VkImage image) {
    if (image == scene.z.image) scene.frame = 0, scene.z.image = VK_NULL_HANDLE;
    if (image == pic.image) pic.tone = pic.waits = 0, pic.image = VK_NULL_HANDLE;
}

void vk_frame_inputs_release(void) {
    VkCtx *c = vk_ctx();
    if (!c) return;
    vk_object_motion_release();
    for (int i = 0; i < SLOTS; i++) {
        Img *all[] = {&slot[i].depth, &slot[i].motion, &slot[i].hudless};
        for (int k = 0; k < 3; k++) {
            if (all[k]->view) vkDestroyImageView(c->device, all[k]->view, NULL);
            if (all[k]->image) vmaDestroyImage(c->vma, all[k]->image, all[k]->alloc);
        }
    }
    if (M.pipe) vkDestroyPipeline(c->device, M.pipe, NULL);
    if (M.pl) vkDestroyPipelineLayout(c->device, M.pl, NULL);
    if (M.dsl) vkDestroyDescriptorSetLayout(c->device, M.dsl, NULL);
    if (M.samp) vkDestroySampler(c->device, M.samp, NULL);
    memset(slot, 0, sizeof slot), memset(&M, 0, sizeof M);
    M.ok = -1;
    memset(&scene, 0, sizeof scene), memset(&pic, 0, sizeof pic), memset(&last, 0, sizeof last);
}
