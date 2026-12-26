// Frame generation (TOTK_FRAME_GEN = 2x, fsr3 or fsr4; off by default, experimental): a frame made between each two of the
// game's, from their motion, shown first, then the game's own frame half an interval later. A C rewrite of Hookshot's
// gpu/vk/vk_framegen.cpp (https://github.com/NotRexed/Hookshot @ fab8cb37641714bd839ae83c2a7bc582bedc4d70, GPL-3.0) with
// its shaders runtime/shaders/fg_*.comp:
//   1. the crop of the window texture is copied into a history image (the game draws over its texture next frame), RGBA8,
//      or RGB10A2 for the PQ picture of the game's own HDR mode, whose steps are even to the eye as sRGB's are
//      and reduced to quarter-size luma;
//   2. block matching of the luma against the frame before: a vector per 16x16 pixels within +-32 pixels, then a 3x3 median;
//   3. the frame at t = 0.5 blends the last frame moved back and the new one forward along the vectors.
// The present thread (vk_backend.c present_main) calls vk_fg_record with the game's texture before its blit, then, when a
// made frame exists, vk_fg_show in place of the blit: the made frame goes through vk_present_image, the history copy of
// the game's frame through vk_present_blit, and its flip waits until half an interval after the made one (under FIFO
// each lands on a vblank, so 2x needs a display of at least 2.1 times the game's rate: fg_pace_fifo_ok). Both go
// through the whole present chain (colour, FSR, SMAA, HDR, overlay), so the overlay is never interpolated. The game's
// texture is read only by the command buffer vk_fg_record submits, and the swapchain is touched only through
// vk_present_image and vk_present_flip.
// Any failure turns the pass off for the session with one log line, and the present goes on as without it.
//
// With fsr3 and fsr4 AMD's code (vk_ffx.h) makes the frame of step 3 from the history images and the frame's inputs
// (vk_frame_inputs.h: depth, camera motion, the picture before the HUD); copying, pacing and presenting stay the same. The
// built-in frame stands in wherever AMD's cannot be had, so the pace never changes: while its set-up runs, for frames
// without inputs (menus, loading), and for the first frame after its history broke (a gap, a camera cut, a new size), of
// which AMD's code gets reset = 1 and its picture is not shown. So the luma is made either way.
#include "vk_ffx.h"

#include <stdio.h>
#include <string.h>

#include "cfg.h"
#include "fg_flow_spv.h"
#include "fg_luma_spv.h"
#include "fg_median_spv.h"
#include "fg_pace.h"
#include "fg_synth_spv.h"
#include "flight.h"
#include "host.h"
#include "platform/platform.h"
#include "ui/menu.h"   // gfx_window_present_mode

#define SDR_FMT VK_FORMAT_R8G8B8A8_UNORM
#define HDR_FMT VK_FORMAT_A2B10G10R10_UNORM_PACK32   // Rec. 2020 PQ

typedef struct {
    VkImage img;
    VmaAllocation alloc;
    VkImageView view;
} Image;

// A compute pipeline over `samplers` combined image samplers (bindings 0..) and one storage image (the next binding),
// pushed with push descriptors, and `push` bytes of push constants.
typedef struct {
    VkDescriptorSetLayout dsl;
    VkPipelineLayout layout;
    VkPipeline pipe;
    uint32_t samplers;
} Pipe;

static struct {
    int tried, dead, said;   // said: bits of the reasons already logged (SAY_*)
    PFN_vkCmdPushDescriptorSetKHR push;
    Pipe luma, flow, median, synth;
    VkSampler nearest, linear;
    VkCommandPool pool;
    VkCommandBuffer cb;
    VkFence fence;
    Image hist[2], luma_img[2], flow_img[2], made;
    uint32_t w, h;        // the crop size the images were made for; 0 = none
    VkFormat fmt;         // of hist and made: SDR_FMT or HDR_FMT
    int hdr_ok;           // HDR_FMT's features: 0 not looked at, 1 enough, -1 not
    VkFormat fmt_ok;      // the last window texture format found to have BLIT_SRC
    VkFormat fmt_bad;     // the last one found without it
    int cur;              // the history image the next frame is copied into; the other holds the frame before
    int shown;            // the history image holding the newest frame (what vk_fg_show presents as the real one)
    int have_prev, fresh;
    int asked;            // vk_frame_inputs_want is on
    int fsr_hud;          // AMD's last frame came with the picture before the HUD
    int fsr_v;            // the version that saw it, 0 = none: its history is broken
    uint64_t fsr_frame;   // the game's number of that frame
    int by;               // what made S.made: 2 the built-in passes, 3 or 4 that version of FSR
    uint64_t last_at;     // when the previous job reached vk_fg_record; 0 = none
    int64_t interval;     // the game's frame interval, fg_pace_interval
    // the 5 s log
    uint64_t t0, real, made_n, no_hist, hitch, over, crop, cut, late;
    uint64_t by_fsr, no_fsr, no_in, broke;   // made by FSR; by the built-in passes: FSR not ready, no inputs, no history
    // ... and the shown frames' spacing (vk_fg_show): gaps between flips of made and game frames, measured when the
    // present calls return (CPU side), and the time a job's present calls took (where vsync blocks)
    uint64_t flip_at;     // the last flip of a job with a made frame; 0 = none, or a frame went out plain since
    uint32_t dev[FG_DEV_BUCKETS];
    uint64_t gaps, gap_sum, off2, shows, block_sum, block_max;
    int fifo_ok;          // the vsync rule's last answer plus one: 0 none yet, 1 no, 2 yes (logged when it changes)
    int fifo_said;        // how many times that was logged
} S;
// S and the images are touched by vk_fg_record (the present thread) and vk_fg_release (the exit, under vk_present.c's g_pl
// first: that order everywhere), so each holds this lock for its whole run; vk_fg_show copies what it needs and presents
// without it.
static PlatMutex fgl = PLAT_MUTEX_INIT;
static uint64_t made_total, last_made_ns;
static uint64_t last_fsr_ns;          // the last frame AMD's code made ...
static int last_fsr_v;                // ... and its version
static uint64_t last_paused_ns;       // the last frame that got no made frame because the game is too fast for 2x here
static uint32_t paused_max_fps;       // ... and the game's highest rate that would have got one
enum { SAY_HDR = 1, SAY_MODE = 2, SAY_GAME = 4, SAY_FMT = 8, SAY_BLIT = 16, SAY_HUD = 32 };

// The setting: 0 off, 2 the built-in passes, 3 or 4 that version of FSR.
static int wanted(void) {
    const char *v = cfg_value("TOTK_FRAME_GEN");
    return !strcmp(v, "2x") ? 2 : !strcmp(v, "fsr3") ? 3 : !strcmp(v, "fsr4") ? 4 : 0;
}

uint64_t vk_fg_counts(int *active) {
    if (active) {
        uint64_t last = __atomic_load_n(&last_made_ns, __ATOMIC_RELAXED), now = kern_now_ns();
        *active = last && now - last < 1000000000ull && wanted() ? 2 : 0;
        // single built-in frames among AMD's do not change the answer: it would flicker on the overlay
        last = __atomic_load_n(&last_fsr_ns, __ATOMIC_ACQUIRE);
        if (*active && wanted() > 2 && last && now - last < 1000000000ull) *active = __atomic_load_n(&last_fsr_v, __ATOMIC_RELAXED);
    }
    return __atomic_load_n(&made_total, __ATOMIC_RELAXED);
}

int vk_fg_paused(void) {
    uint64_t last = __atomic_load_n(&last_paused_ns, __ATOMIC_ACQUIRE);
    if (!last || kern_now_ns() - last >= 1000000000ull || !wanted()) return 0;
    return (int)__atomic_load_n(&paused_max_fps, __ATOMIC_RELAXED);
}

static void note_paused(uint64_t now, int fifo, int tearing) {
    __atomic_store_n(&paused_max_fps, (uint32_t)fg_pace_max_fps(fifo, tearing, gfx_window_refresh_hz()), __ATOMIC_RELAXED);
    __atomic_store_n(&last_paused_ns, now, __ATOMIC_RELEASE);
}

static void say(int bit, const char *msg, int arg) {
    if (S.said & bit) return;
    S.said |= bit;
    rt_log(msg, arg);
}

static VkResult make_pipe(VkCtx *c, Pipe *p, const uint32_t *code, size_t size, uint32_t samplers, uint32_t push) {
    VkDescriptorSetLayoutBinding b[4];
    for (uint32_t i = 0; i <= samplers; i++)
        b[i] = (VkDescriptorSetLayoutBinding){.binding = i, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                                              .descriptorCount = 1, .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT};
    b[samplers].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    VkDescriptorSetLayoutCreateInfo dci = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
                                           .flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR,
                                           .bindingCount = samplers + 1, .pBindings = b};
    VkResult r = vkCreateDescriptorSetLayout(c->device, &dci, NULL, &p->dsl);
    if (r != VK_SUCCESS) return r;
    VkPushConstantRange pr = {VK_SHADER_STAGE_COMPUTE_BIT, 0, push};
    VkPipelineLayoutCreateInfo li = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1,
                                     .pSetLayouts = &p->dsl, .pushConstantRangeCount = push ? 1 : 0, .pPushConstantRanges = &pr};
    if ((r = vkCreatePipelineLayout(c->device, &li, NULL, &p->layout)) != VK_SUCCESS) return r;
    VkShaderModuleCreateInfo mi = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = size, .pCode = code};
    VkShaderModule m = VK_NULL_HANDLE;
    if ((r = vkCreateShaderModule(c->device, &mi, NULL, &m)) != VK_SUCCESS) return r;
    VkComputePipelineCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
                                      .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                                                .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = m, .pName = "main"},
                                      .layout = p->layout};
    r = vkCreateComputePipelines(c->device, VK_NULL_HANDLE, 1, &ci, NULL, &p->pipe);
    vkDestroyShaderModule(c->device, m, NULL);
    p->samplers = samplers;
    return r;
}

static void free_pipe(VkCtx *c, Pipe *p) {
    if (p->pipe) vkDestroyPipeline(c->device, p->pipe, NULL);
    if (p->layout) vkDestroyPipelineLayout(c->device, p->layout, NULL);
    if (p->dsl) vkDestroyDescriptorSetLayout(c->device, p->dsl, NULL);
    memset(p, 0, sizeof *p);
}

static void free_image(VkCtx *c, Image *i) {
    if (i->view) vkDestroyImageView(c->device, i->view, NULL);
    if (i->img) vmaDestroyImage(c->vma, i->img, i->alloc);
    memset(i, 0, sizeof *i);
}

static int make_image(VkCtx *c, Image *i, VkFormat fmt, uint32_t w, uint32_t h, VkImageUsageFlags usage) {
    VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = fmt,
                            .extent = {w, h, 1}, .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
                            .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = usage};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    if (vmaCreateImage(c->vma, &ci, &ai, &i->img, &i->alloc, NULL) != VK_SUCCESS) {
        i->img = VK_NULL_HANDLE;
        return 0;
    }
    VkImageViewCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = i->img,
                                .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = fmt,
                                .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    if (vkCreateImageView(c->device, &vi, NULL, &i->view) != VK_SUCCESS) {
        i->view = VK_NULL_HANDLE;
        free_image(c, i);
        return 0;
    }
    return 1;
}

static void free_images(VkCtx *c) {
    for (int i = 0; i < 2; i++) free_image(c, &S.hist[i]), free_image(c, &S.luma_img[i]), free_image(c, &S.flow_img[i]);
    free_image(c, &S.made);
    S.w = S.h = 0;
    S.have_prev = 0;
}

// Everything the pass made, for the session's end or a failed set-up. The device is idle or nothing was submitted.
static void free_all(VkCtx *c) {
    free_images(c);
    free_pipe(c, &S.luma), free_pipe(c, &S.flow), free_pipe(c, &S.median), free_pipe(c, &S.synth);
    if (S.nearest) vkDestroySampler(c->device, S.nearest, NULL);
    if (S.linear) vkDestroySampler(c->device, S.linear, NULL);
    if (S.fence) vkDestroyFence(c->device, S.fence, NULL);
    if (S.pool) vkDestroyCommandPool(c->device, S.pool, NULL);   // frees the command buffer
    S.nearest = S.linear = VK_NULL_HANDLE, S.fence = VK_NULL_HANDLE, S.pool = VK_NULL_HANDLE, S.cb = VK_NULL_HANDLE;
}

static void ask_inputs(int on) {
    if (S.asked != on) S.asked = on, vk_frame_inputs_want(VK_INPUTS_FRAMEGEN, on);
}

static int fail(VkCtx *c, const char *what) {
    rt_log("fg: %s: off", what);
    S.dead = 1;
    vk_queue_lock();   // an earlier present may still read the images
    vkDeviceWaitIdle(c->device);
    vk_queue_unlock();
    free_all(c);
    ask_inputs(0);
    vk_ffx_close(c);
    return 0;
}

#define PICTURE_NEEDS (VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | \
                       VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT | VK_FORMAT_FEATURE_BLIT_SRC_BIT | \
                       VK_FORMAT_FEATURE_BLIT_DST_BIT)

// Whether made frames can be had in the format of the game's HDR picture.
static int hdr_images(VkCtx *c) {
    if (!S.hdr_ok) {
        VkFormatProperties fp;
        vkGetPhysicalDeviceFormatProperties(c->phys, HDR_FMT, &fp);
        S.hdr_ok = (fp.optimalTilingFeatures & PICTURE_NEEDS) == PICTURE_NEEDS ? 1 : -1;
    }
    return S.hdr_ok > 0;
}

static int init(VkCtx *c) {
    S.tried = 1;
    S.push = (PFN_vkCmdPushDescriptorSetKHR)vkGetDeviceProcAddr(c->device, "vkCmdPushDescriptorSetKHR");
    if (!S.push) return fail(c, "no push descriptors");
    // storage and sampled use of what the passes make, with linear filtering where the linear sampler reads
    const struct { VkFormat f; VkFormatFeatureFlags need; } fmts[] = {
        {VK_FORMAT_R16_SFLOAT, VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT},
        {VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT},
        {SDR_FMT, PICTURE_NEEDS},
    };
    for (size_t i = 0; i < sizeof fmts / sizeof *fmts; i++) {
        VkFormatProperties fp;
        vkGetPhysicalDeviceFormatProperties(c->phys, fmts[i].f, &fp);
        if ((fp.optimalTilingFeatures & fmts[i].need) != fmts[i].need) {
            char msg[96];
            snprintf(msg, sizeof msg, "format %d lacks storage, sampled or blit support", (int)fmts[i].f);
            return fail(c, msg);
        }
    }
    const struct { Pipe *p; const char *name; const uint32_t *code; size_t size; uint32_t samplers, push; } pipes[] = {
        {&S.luma, "luma", fg_luma_spv, sizeof fg_luma_spv, 1, 0},
        {&S.flow, "flow", fg_flow_spv, sizeof fg_flow_spv, 2, 0},
        {&S.median, "median", fg_median_spv, sizeof fg_median_spv, 1, 0},
        {&S.synth, "synth", fg_synth_spv, sizeof fg_synth_spv, 3, 4},
    };
    for (size_t i = 0; i < sizeof pipes / sizeof *pipes; i++) {
        VkResult r = make_pipe(c, pipes[i].p, pipes[i].code, pipes[i].size, pipes[i].samplers, pipes[i].push);
        if (r != VK_SUCCESS) {
            char msg[64];
            snprintf(msg, sizeof msg, "pipeline %s not made (%d): off for this session", pipes[i].name, (int)r);
            rt_log("fg: %s", msg);
            S.dead = 1;
            free_all(c);
            return 0;
        }
    }
    VkSamplerCreateInfo si = {.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
                              .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                              .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                              .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, .maxLod = 0.25f};
    VkSamplerCreateInfo li = si;
    li.magFilter = li.minFilter = VK_FILTER_LINEAR;
    VkCommandPoolCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                                  .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, .queueFamilyIndex = c->gfx_family};
    VkFenceCreateInfo fi = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, .flags = VK_FENCE_CREATE_SIGNALED_BIT};
    VkResult r = vkCreateSampler(c->device, &si, NULL, &S.nearest);
    if (r == VK_SUCCESS) r = vkCreateSampler(c->device, &li, NULL, &S.linear);
    if (r == VK_SUCCESS) r = vkCreateCommandPool(c->device, &pi, NULL, &S.pool);
    if (r == VK_SUCCESS) {
        VkCommandBufferAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = S.pool,
                                          .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
        r = vkAllocateCommandBuffers(c->device, &ai, &S.cb);
    }
    if (r == VK_SUCCESS) r = vkCreateFence(c->device, &fi, NULL, &S.fence);
    if (r != VK_SUCCESS) {
        char msg[64];
        snprintf(msg, sizeof msg, "set-up failed (%d)", (int)r);
        return fail(c, msg);
    }
    return 1;
}

// Images for a w x h crop in fmt. A new size or format waits for the device (the earlier jobs' images may still be read)
// and starts the history again.
static int ensure_images(VkCtx *c, uint32_t w, uint32_t h, VkFormat fmt) {
    if (S.w == w && S.h == h && S.fmt == fmt) return 1;
    if (S.w) {   // earlier jobs' images may still be read; the first allocation has nothing to wait for
        vk_queue_lock();   // vkDeviceWaitIdle needs every queue left alone
        vkDeviceWaitIdle(c->device);
        vk_queue_unlock();
    }
    free_images(c);
    uint32_t qw = (w + 3) / 4, qh = (h + 3) / 4, cw = (qw + 3) / 4, ch = (qh + 3) / 4;
    const VkImageUsageFlags work = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    int ok = make_image(c, &S.made, fmt, w, h, work | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
    for (int i = 0; i < 2 && ok; i++)
        ok = make_image(c, &S.hist[i], fmt, w, h, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                                                     VK_IMAGE_USAGE_TRANSFER_SRC_BIT) &&
             make_image(c, &S.luma_img[i], VK_FORMAT_R16_SFLOAT, qw, qh, work) &&
             make_image(c, &S.flow_img[i], VK_FORMAT_R16G16B16A16_SFLOAT, cw, ch, work);
    if (!ok) {
        char msg[64];
        snprintf(msg, sizeof msg, "images %ux%u not made", w, h);
        return fail(c, msg);
    }
    S.w = w, S.h = h, S.fmt = fmt, S.fresh = 1;
    rt_log("fg: frame generation 2x on (experimental): made at %ux%u, history %s", w, h, fmt == HDR_FMT ? "RGB10A2 (HDR)" : "RGBA8");
    return 1;
}

static void full_barrier(VkCommandBuffer cb) {
    VkMemoryBarrier2 m = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                          .srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT | VK_ACCESS_2_MEMORY_READ_BIT,
                          .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                          .dstAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT | VK_ACCESS_2_MEMORY_READ_BIT};
    VkDependencyInfo d = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &m};
    vkCmdPipelineBarrier2(cb, &d);
}

// The first command buffer after (re)allocation moves every image to GENERAL, where they stay.
static void to_general(VkCommandBuffer cb) {
    const Image *all[] = {&S.hist[0], &S.hist[1], &S.luma_img[0], &S.luma_img[1], &S.flow_img[0], &S.flow_img[1], &S.made};
    VkImageMemoryBarrier2 b[7];
    for (int i = 0; i < 7; i++)
        b[i] = (VkImageMemoryBarrier2){.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
                                       .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                                       .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                                       .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT,
                                       .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                                       .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                       .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .image = all[i]->img,
                                       .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    VkDependencyInfo d = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .imageMemoryBarrierCount = 7, .pImageMemoryBarriers = b};
    vkCmdPipelineBarrier2(cb, &d);
}

// One dispatch over w x h in 8x8 groups: `in` are the sampled inputs (bindings 0..), out the storage image after them.
static void pass(VkCommandBuffer cb, const Pipe *p, const VkDescriptorImageInfo *in, VkImageView out, uint32_t w,
                 uint32_t h, const void *push, uint32_t push_bytes) {
    VkDescriptorImageInfo oi = {VK_NULL_HANDLE, out, VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet ws[4];
    for (uint32_t i = 0; i <= p->samplers; i++)
        ws[i] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = i, .descriptorCount = 1,
                                       .descriptorType = i < p->samplers ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER
                                                                         : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                                       .pImageInfo = i < p->samplers ? &in[i] : &oi};
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, p->pipe);
    S.push(cb, VK_PIPELINE_BIND_POINT_COMPUTE, p->layout, 0, p->samplers + 1, ws);
    if (push_bytes) vkCmdPushConstants(cb, p->layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, push_bytes, push);
    vkCmdDispatch(cb, (w + 7) / 8, (h + 7) / 8, 1);
    full_barrier(cb);
}

static void log_stats(uint64_t now) {
    if (!S.t0) S.t0 = now;
    if (now - S.t0 < 5000000000ull) return;
    double s = (double)(now - S.t0) / 1e9;
    rt_log("fg: %.1f s: real %.1f fps, shown %.1f fps, made %u; skipped: no history %u, hitch %u, over refresh %u, crop %u; "
           "real cut short %u; late >2 ms %u", s, (double)S.real / s, (double)(S.real + S.made_n) / s, (unsigned)S.made_n,
           (unsigned)S.no_hist, (unsigned)S.hitch, (unsigned)S.over, (unsigned)S.crop, (unsigned)S.cut, (unsigned)S.late);
    if (wanted() > 2)
        rt_log("fg: %.1f s: made by FSR %u; by the built-in 2x: FSR not ready %u, no inputs %u, its history restarted %u", s,
               (unsigned)S.by_fsr, (unsigned)S.no_fsr, (unsigned)S.no_in, (unsigned)S.broke);
    // the spacing of the shown frames against interval / 2, and the present calls' time per job with a made frame
    if (S.gaps)
        rt_log("fg: %.1f s: spacing %llu gaps, mean %.2f ms (target %.2f), off >2 ms %.1f%%, p99 off %.1f ms; "
               "present calls mean %.2f ms, max %.2f ms", s, (unsigned long long)S.gaps, (double)S.gap_sum / S.gaps / 1e6,
               (double)(S.interval / 2) / 1e6, 100.0 * (double)S.off2 / S.gaps, (double)fg_pace_dev_pct(S.dev, 99.0) / 1e6,
               S.shows ? (double)S.block_sum / S.shows / 1e6 : 0.0, (double)S.block_max / 1e6);
    S.t0 = now, S.real = S.made_n = S.no_hist = S.hitch = S.over = S.crop = S.cut = S.late = 0;
    S.by_fsr = S.no_fsr = S.no_in = S.broke = 0;
    memset(S.dev, 0, sizeof S.dev);
    S.gaps = S.gap_sum = S.off2 = S.shows = S.block_sum = S.block_max = 0;
}

// AMD's part of a frame's commands, the history copy of it done. Returns the version that made S.made, 0 when the
// built-in passes have to. in: the frame's inputs, NULL without them.
static int record_fsr(VkCommandBuffer cb, const VkFrameInputs *in, int v, int64_t gap, int hitch) {
    if (!in || !v) {
        S.fsr_v = 0;
        return 0;
    }
    int hud = vk_ffx_hudless_ok(in, S.w, S.h, S.fmt);
    if (!hud && in->hudless.image && !(S.said & SAY_HUD)) {
        S.said |= SAY_HUD;
        rt_log("fg: the picture before the HUD is %ux%u format %d, the shown one %ux%u format %d: FSR goes without it",
               in->hudless.w, in->hudless.h, (int)in->hudless.format, S.w, S.h, (int)S.fmt);
    }
    // a switch between with and without the picture before the HUD breaks the history too: it would hold the other kind
    int follows = S.fsr_v == v && S.have_prev && !hitch && !in->reset && S.fsr_frame + 1 == in->frame && S.fsr_hud == hud;
    int ok = vk_ffx_record(cb, in, S.hist[S.cur].img, S.made.img, gap && !hitch ? (float)gap / 1e6f : 16.7f, !follows);
    full_barrier(cb);
    S.fsr_v = ok ? v : 0, S.fsr_hud = hud, S.fsr_frame = in->frame;
    return ok && follows ? v : 0;
}

static int record(VkImage src, VkFormat fmt, int w, int h, const int crop[4], uint64_t frame) {
    VkCtx *c = vk_ctx();
    if (S.dead || !c) return 0;
    if (gfx_window_closing()) return 0;   // the exit is about to free everything below
    const int want = wanted();
    if (want < 3) ask_inputs(0), vk_ffx_close(c), S.fsr_v = 0;
    if (!want) {   // off, or turned off while running: hand the images back
        __atomic_store_n(&last_made_ns, 0, __ATOMIC_RELAXED);
        if (S.w) {
            vk_queue_lock();
            vkDeviceWaitIdle(c->device);
            vk_queue_unlock();
            free_images(c);
        }
        S.last_at = 0;
        return 0;
    }
    // the crop as vk_present_image reads it
    int cx = 0, cy = 0, cw = w, ch = h;
    if (crop && crop[2] > 0 && crop[3] > 0) cx = crop[0], cy = crop[1], cw = crop[2], ch = crop[3];
    if (cx < 0) cx = 0;
    if (cy < 0) cy = 0;
    if (cx + cw > w) cw = w - cx;
    if (cy + ch > h) ch = h - cy;
    if (cw <= 0 || ch <= 0) return 0;
    // Where no frames are made (one log line each): the game's HDR picture on a GPU without its format; TotK, whose
    // back-edge pacing (vk_backend.c present_hold) the paced show replaces; window textures that are not 8-bit UNORM; and
    // FIFO (vsync, and the relaxed FIFO vk_present.c gives in place of a missing mailbox) on a display under
    // FG_FIFO_ROOM times the game's rate, where the two acquires and presents of a job would block the present thread and
    // halve the game's rate (fg_pace_fifo_ok). Above it each present waits for one vblank at most: 2x at 60 fps needs 126 Hz.
    const char *mode = gfx_window_present_mode();
    uint64_t now = kern_now_ns();
    int64_t gap = S.last_at ? (int64_t)(now - S.last_at) : 0;
    int hitch = S.last_at && fg_pace_hitch(gap);
    int skip = 0;
    const int hdr = hdr_native_picture(fmt);
    if (hdr && !hdr_images(c)) skip = 1, say(SAY_HDR, "fg: this GPU cannot write the HDR picture's format: no made frames", 0);
    else if (rt_game_version != 0) skip = 1, say(SAY_GAME, "fg: not Bananza: no made frames", 0);
    else if (!hdr && fmt != VK_FORMAT_R8G8B8A8_UNORM && fmt != VK_FORMAT_B8G8R8A8_UNORM)
        skip = 1, say(SAY_FMT, "fg: window texture format %d is not 8-bit UNORM: no made frames", (int)fmt);
    else if (!*mode) skip = 1;   // no swapchain yet
    else if (!strcmp(mode, "fifo")) {
        // the game's rate is followed while refused (skip 2), so a game that slows down can qualify
        int64_t iv = gap && !hitch ? fg_pace_interval(S.interval, gap) : S.interval;
        double hz = gfx_window_refresh_hz();
        int ok = fg_pace_fifo_ok(iv, hz);
        if (ok + 1 != S.fifo_ok && S.fifo_said < 16) {   // each change, bounded in case the rate sits on the line
            S.fifo_said++;
            double fps = iv > 0 ? 1e9 / (double)iv : 60.0;
            rt_log("fg: present mode fifo at %.0f Hz: %s (2x under vsync needs %.0f Hz at the game's %.0f fps)",
                   hz > 0 ? hz : 60.0, ok ? "made frames on" : "no made frames", FG_FIFO_ROOM * fps, fps);
        }
        S.fifo_ok = ok + 1;
        if (!ok) skip = 2, S.interval = iv, note_paused(now, 1, 0);
    } else if (strcmp(mode, "mailbox") && strcmp(mode, "immediate")) {
        skip = 1;
        if (!(S.said & SAY_MODE)) S.said |= SAY_MODE, rt_log("fg: present mode %s: no made frames", mode);
    }
    if (skip) {
        S.have_prev = 0, S.last_at = skip == 2 ? now : 0;
        return 0;
    }
    if (!S.tried && !init(c)) return 0;
    if (fmt != S.fmt_ok) {
        if (fmt != S.fmt_bad) {
            VkFormatProperties fp;
            vkGetPhysicalDeviceFormatProperties(c->phys, fmt, &fp);
            S.fmt_bad = (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_SRC_BIT) ? 0 : fmt;
        }
        if (fmt == S.fmt_bad) {   // this texture only: the frame goes out plain
            say(SAY_BLIT, "fg: format %d has no blit source: no made frames", (int)fmt);
            S.have_prev = 0, S.last_at = 0;
            return 0;
        }
        S.fmt_ok = fmt;
    }
    S.last_at = now;
    log_stats(now);
    if (gap && !hitch) S.interval = fg_pace_interval(S.interval, gap);
    if (S.w && ((uint32_t)cw != S.w || (uint32_t)ch != S.h)) S.crop++;
    if (hitch) S.hitch++;
    if (!ensure_images(c, (uint32_t)cw, (uint32_t)ch, hdr ? HDR_FMT : SDR_FMT)) return 0;
    int blend = S.have_prev && !hitch;   // ensure_images cleared have_prev on a new size
    int tearing = !strcmp(mode, "immediate");
    int over = blend && fg_pace_over_refresh(S.interval, gfx_window_refresh_hz(), tearing);
    if (over) blend = 0, S.over++, note_paused(now, 0, tearing);   // the display has no use for 2x
    if (!blend && !hitch && !S.fresh && !S.have_prev) S.no_hist++;
    S.real++;

    // The previous job's command buffer is done long ago; the wait is for the fence's sake. AMD's code relies on it too:
    // it reuses its descriptor sets and constant buffers after FFX_MAX_QUEUED_FRAMES (4) frames, and with this wait at
    // most one is unfinished, whatever the frame rate.
    if (vkWaitForFences(c->device, 1, &S.fence, VK_TRUE, 5000000000ull) != VK_SUCCESS) return fail(c, "fence wait timed out");
    VkFrameInputs in;
    int have_in = 0, fsr = 0;
    if (want > 2) {
        // The game shows a few SDR frames before it switches to its HDR mode: no set-up for them, FSR 4 would keep its memory
        const int soon_hdr = !hdr && hdr_native_on() && gfx_window_hdr10();
        int never = 0;
        have_in = S.asked && vk_frame_inputs_take(frame, &in);
        fsr = soon_hdr ? 0 : vk_ffx_open(c, want, S.w, S.h, S.fmt, have_in ? in.depth.w : 0, have_in ? in.depth.h : 0, &never);
        ask_inputs(!never);
    }
    VkCommandBufferBeginInfo bi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                   .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    vkResetCommandBuffer(S.cb, 0);
    vkBeginCommandBuffer(S.cb, &bi);
    VkCommandBuffer cb = S.cb;
    if (S.fresh) to_general(cb);
    S.fresh = 0;
    const int cur = S.cur, prev = cur ^ 1;
    const uint32_t uw = (uint32_t)cw, uh = (uint32_t)ch, qw = (uw + 3) / 4, qh = (uh + 3) / 4, fw = (qw + 3) / 4,
                   fh = (qh + 3) / 4;
    full_barrier(cb);   // the game's writes (earlier submissions) and the earlier presents' reads of our images
    VkImageBlit region = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                          .srcOffsets = {{cx, cy, 0}, {cx + cw, cy + ch, 1}},
                          .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .dstOffsets = {{0, 0, 0}, {cw, ch, 1}}};
    vkCmdBlitImage(cb, src, VK_IMAGE_LAYOUT_GENERAL, S.hist[cur].img, VK_IMAGE_LAYOUT_GENERAL, 1, &region, VK_FILTER_NEAREST);
    full_barrier(cb);
    const VkImageLayout G = VK_IMAGE_LAYOUT_GENERAL;
    VkDescriptorImageInfo tex[3];
    tex[0] = (VkDescriptorImageInfo){S.nearest, S.hist[cur].view, G};
    pass(cb, &S.luma, tex, S.luma_img[cur].view, qw, qh, NULL, 0);
    // no work for AMD's code while the display has no use for its frames
    S.by = want > 2 ? record_fsr(cb, have_in && !over ? &in : NULL, fsr, gap, hitch) : 0;
    if (S.by && blend) S.by_fsr++;
    else if (blend && want > 2) S.no_fsr += !fsr, S.no_in += fsr && !have_in, S.broke += fsr && have_in;
    if (blend && !S.by) {
        S.by = 2;
        tex[0] = (VkDescriptorImageInfo){S.nearest, S.luma_img[prev].view, G};
        tex[1] = (VkDescriptorImageInfo){S.nearest, S.luma_img[cur].view, G};
        pass(cb, &S.flow, tex, S.flow_img[0].view, fw, fh, NULL, 0);
        tex[0] = (VkDescriptorImageInfo){S.nearest, S.flow_img[0].view, G};
        pass(cb, &S.median, tex, S.flow_img[1].view, fw, fh, NULL, 0);
        const float t = 0.5f;
        tex[0] = (VkDescriptorImageInfo){S.linear, S.hist[prev].view, G};
        tex[1] = (VkDescriptorImageInfo){S.linear, S.hist[cur].view, G};
        tex[2] = (VkDescriptorImageInfo){S.nearest, S.flow_img[1].view, G};
        pass(cb, &S.synth, tex, S.made.view, uw, uh, &t, sizeof t);
    }
    // the last barrier orders later writes to the game's texture (the next submissions) after our blit's read of it
    vkEndCommandBuffer(cb);
    VkCommandBufferSubmitInfo cbi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, .commandBuffer = cb};
    VkSubmitInfo2 si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2, .commandBufferInfoCount = 1, .pCommandBufferInfos = &cbi};
    vkResetFences(c->device, 1, &S.fence);
    vk_queue_lock();
    VkResult r = vkQueueSubmit2(c->gfx_queue, 1, &si, S.fence);
    vk_queue_unlock();
    if (have_in) vk_frame_inputs_done(frame);
    if (r != VK_SUCCESS) {
        vk_device_fault_report(r);
        char msg[64];
        snprintf(msg, sizeof msg, "submit failed (%d)", (int)r);
        return fail(c, msg);
    }
    S.shown = cur;
    S.cur = prev;
    S.have_prev = 1;
    if (blend) S.made_n++;
    return blend;
}

int vk_fg_record(VkImage src, VkFormat fmt, int w, int h, const int crop[4], uint64_t frame) {
    plat_mutex_lock(&fgl);
    int r = record(src, fmt, w, h, crop, frame);
    if (!r) S.flip_at = 0;   // this frame goes out plain: the next gap is not a made/real one
    plat_mutex_unlock(&fgl);
    return r;
}

void vk_fg_show(int (*pending)(void), uint64_t frame) {
    plat_mutex_lock(&fgl);
    VkImage made = S.made.img, real = S.hist[S.shown].img;
    int w = (int)S.w, h = (int)S.h, by = S.by;
    int64_t interval = S.interval;
    VkFormat fmt = S.fmt;
    plat_mutex_unlock(&fgl);
    if (!made || !real) return;   // released meanwhile
    uint64_t t0 = kern_now_ns();
    vk_present_image(made, VK_IMAGE_LAYOUT_GENERAL, fmt, w, h, NULL);
    uint64_t made_at = kern_now_ns();
    __atomic_add_fetch(&made_total, 1, __ATOMIC_RELAXED);
    __atomic_store_n(&last_made_ns, made_at, __ATOMIC_RELAXED);
    if (by > 2) __atomic_store_n(&last_fsr_v, by, __ATOMIC_RELAXED), __atomic_store_n(&last_fsr_ns, made_at, __ATOMIC_RELEASE);
    if (frame) vk_thumbs_frame(frame);   // the thumbnail and the dump name the game's frame, not the made one
    uint64_t b0 = kern_now_ns();
    vk_present_blit(real, VK_IMAGE_LAYOUT_GENERAL, fmt, w, h, NULL);
    uint64_t b1 = kern_now_ns();
    // the game's frame goes out half an interval after the made one, or at once when a newer job waits: the present
    // thread must not hold it back (vk_backend.c present_hold)
    uint64_t due = (uint64_t)fg_pace_due((int64_t)made_at, interval), now;
    int cut = 0;
    while ((now = kern_now_ns()) < due) {
        if (pending()) {
            cut = 1;
            break;
        }
        uint64_t step = due - now;
        plat_wait_ns(step > 1000000 ? 1000000 : step);
    }
    uint64_t f0 = kern_now_ns();
    vk_present_flip();
    uint64_t real_at = kern_now_ns();
    plat_mutex_lock(&fgl);
    S.cut += cut;
    S.late += now > due + 2000000;
    // the spacing: the previous job's real flip to this made one (unless a plain frame or a hitch came between), then
    // this made flip to its real one, each against interval / 2. Both stamps are taken when the present call returns.
    uint64_t gaps[2] = {S.flip_at && !fg_pace_hitch((int64_t)(made_at - S.flip_at)) ? made_at - S.flip_at : 0,
                        real_at - made_at};
    for (int i = 0; i < 2; i++) {
        if (!gaps[i]) continue;
        int64_t off = (int64_t)gaps[i] - interval / 2;
        S.dev[fg_pace_dev_bucket((int64_t)gaps[i], interval)]++;
        S.gaps++;
        S.gap_sum += gaps[i];
        S.off2 += off > 2000000 || off < -2000000;
    }
    S.flip_at = real_at;
    uint64_t block = (made_at - t0) + (b1 - b0) + (real_at - f0);
    S.shows++;
    S.block_sum += block;
    if (block > S.block_max) S.block_max = block;
    plat_mutex_unlock(&fgl);
}

void vk_fg_release(void) {
    VkCtx *c = vk_ctx();
    plat_mutex_lock(&fgl);
    __atomic_store_n(&last_made_ns, 0, __ATOMIC_RELAXED);
    if (c) vk_ffx_release(c);
    if (c && S.tried) {
        free_all(c);
        memset(&S, 0, sizeof S);
    }
    plat_mutex_unlock(&fgl);
}
