// The temporal upscalers of Splatoon Raiders' 3D scene (vk_upscale.h). FSR 3 and 4 from AMD's DLLs are called in
// vk_ffx_upscale.c, FSR 3.1 built from its source in vk_fsr3.cpp, NVIDIA's DLSS in vk_dlss.c; the depth, motion vectors
// and camera come from vk_frame_inputs.c. This file picks one, keeps the images around it and decides the jitter.
//
// The picture is taken right after the tone mapping, before the game's own anti-aliasing and upscaling passes: what those
// blend can no longer be told apart by a history. In SDR it is sRGB-encoded for AMD's DLLs and DLSS, but FSR 3.1's source
// assumes linear colour and gets that; in the game's HDR mode it is linear for all of them and goes above 1. The upscaler
// works on images of our own only, so that the game may change its render size (it does while loading) or free its images
// at any time. FSR reads the picture from the upper left of an image as large as
// the output, and so goes through such a change; DLSS starts anew then and gets an image of the picture's own size.
//
// FSR 3 also gets a mask of what moved without motion vectors (vk_upscale_mask.h), made with the picture of the frame before.
#include "vk_upscale.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "cfg.h"
#include "gfx.h"
#include "host.h"
#include "platform/platform.h"
#include "upscale_convert_spv.h"
#include "vk_dlss.h"
#include "vk_ffx_upscale.h"
#include "vk_fsr3.h"
#include "vk_upscale_mask.h"

#define F16 VK_FORMAT_R16G16B16A16_SFLOAT
#define MASK VK_FORMAT_R8_UNORM
enum { BUILT_IN = 2, DLSS = 5 };   // what upscales, besides AMD's versions 3 and 4 by their number: FSR 3.1 from its source

typedef struct { VkImage image; VmaAllocation alloc; VkImageView view; } Img;

static struct {
    unsigned seen;              // cfg_version of the setting read, + 1
    int want;                   // 0 none, 3, 4, DLSS
    Img in[2], out, lin;        // the pictures for the upscaler, its result, the result decoded
    Img mask;
    uint32_t w, h;
    uint32_t iw, ih, mw, mh;    // the size of in, and of mask
    int at;                     // the one of in this frame's picture goes to
    uint64_t holds[2];          // the frame whose picture is in it
    int built_in;               // FSR 3.1 from its source is in use, or being made
    uint32_t w0, h0;            // the output size of the frames before,
    uint64_t since;             // and since when they have it
    // the last frame upscaled
    uint64_t frame, ns;
    VkImage depth;
    uint32_t rw, rh;
    int by, hdr;                // what upscaled it
    uint32_t n;                 // frames with a jitter so far
    struct { uint64_t frame; float x, y; } jit;
    uint64_t done, resets;      // for the log
} S;
static struct { int ok; VkDescriptorSetLayout dsl; VkPipelineLayout pl; VkPipeline pipe; VkSampler samp; } P = {.ok = -1};
static uint64_t active;         // the frame of the last upscaling << 3 | by
static int none;                // the chosen one cannot be had

void vk_upscale_poll(void) {
    // Every time, as the one given up may still be in the making, or in the command buffer that is being recorded
    if (S.want < 3 || S.want == DLSS) fsr3_close(), vk_ffx_upscale_close();
    unsigned v = cfg_version() + 1;
    if (S.seen == v) return;
    S.seen = v;
    const char *s = strcmp(rt_game_target, "raiders") ? "" : cfg_value("TOTK_RAIDERS_UPSCALER");
    int want = !strcmp(s, "fsr3") ? 3 : !strcmp(s, "fsr4") ? 4 : !strcmp(s, "dlss") ? DLSS : 0;
    if (want == S.want) return;
    S.want = want, S.frame = 0;   // another one starts without a history
    __atomic_store_n(&none, 0, __ATOMIC_RELAXED);
    vk_frame_inputs_want(VK_INPUTS_UPSCALER, want != 0);
    if (want < 3 || want == DLSS) S.built_in = 0;
}

int gfx_upscaler_state(void) {
    if (__atomic_load_n(&none, __ATOMIC_RELAXED)) return -1;
    uint64_t a = __atomic_load_n(&active, __ATOMIC_RELAXED), now = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED);
    return a && now < (a >> 3) + 30 ? (int)(a & 7) : 0;
}

static float halton(uint32_t i, uint32_t b) {
    float f = 1, r = 0;
    for (; i; i /= b) f /= (float)b, r += f * (float)(i % b);
    return r;
}

void vk_upscale_jitter(uint64_t frame, VkImage depth, uint32_t w, uint32_t h, float j[2]) {
    j[0] = j[1] = 0;
    if (!S.want || !S.frame || frame > S.frame + 2 || depth != S.depth || w != S.rw || h != S.rh) return;
    if (S.jit.frame != frame) {
        // As many places as AMD and NVIDIA ask for: 8 per output pixel of a render pixel, and 16 at the least
        double r = (double)S.w / w;
        uint32_t phases = (uint32_t)ceil(8 * r * r - 1e-6);
        phases = phases < 16 ? 16 : phases > 72 ? 72 : phases;
        uint32_t i = S.n++ % phases + 1;
        S.jit.frame = frame, S.jit.x = halton(i, 2) - 0.5f, S.jit.y = halton(i, 3) - 0.5f;
    }
    j[0] = S.jit.x, j[1] = S.jit.y;
}

float vk_upscale_bias(void) {
    static float extra = -100;   // DKB_UPSCALE_BIAS: added to it, for comparisons
    if (extra == -100) extra = getenv("DKB_UPSCALE_BIAS") ? (float)atof(getenv("DKB_UPSCALE_BIAS")) : 0;
    return S.w ? log2f((float)S.rw / (float)S.w) - 1 + extra : 0;
}

// ---- images and the converting pass

static void drop(Img *i) {   // earlier submissions may still use it
    if (i->view) vk_defer_view(i->view);
    if (i->image) vk_defer_image(i->image, i->alloc);
    *i = (Img){0};
}

static int make(VkCommandBuffer cb, Img *i, VkFormat format, uint32_t w, uint32_t h) {
    VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = format,
                            .extent = {w, h, 1}, .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
                            .tiling = VK_IMAGE_TILING_OPTIMAL,
                            .usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                                     VK_IMAGE_USAGE_TRANSFER_DST_BIT};   // DST: tests/ngx_stand_in.c
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    if (vmaCreateImage(vk_ctx()->vma, &ci, &ai, &i->image, &i->alloc, NULL) != VK_SUCCESS) return i->image = VK_NULL_HANDLE, 0;
    const VkImageSubresourceRange rg = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VkImageViewCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = i->image,
                                .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = format, .subresourceRange = rg};
    if (vkCreateImageView(vk_ctx()->device, &vi, NULL, &i->view) != VK_SUCCESS) return i->view = VK_NULL_HANDLE, drop(i), 0;
    VkImageMemoryBarrier2 b = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
                               .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                               .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT,
                               .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                               .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                               .image = i->image, .subresourceRange = rg};
    VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &b};
    vkCmdPipelineBarrier2(cb, &di);
    return 1;
}

static int pipe_init(void) {
    if (P.ok >= 0) return P.ok;
    P.ok = 0;
    VkDevice d = vk_ctx()->device;
    VkDescriptorSetLayoutBinding b[2] = {{0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
                                         {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL}};
    VkDescriptorSetLayoutCreateInfo dci = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
                                           .flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR,
                                           .bindingCount = 2, .pBindings = b};
    VkPushConstantRange pr = {VK_SHADER_STAGE_COMPUTE_BIT, 0, 16};
    VkSamplerCreateInfo si = {.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    VkShaderModuleCreateInfo mi = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = sizeof upscale_convert_spv,
                                   .pCode = upscale_convert_spv};
    VkShaderModule m = VK_NULL_HANDLE;
    if (!vk_pipeline_push_fn() || vkCreateDescriptorSetLayout(d, &dci, NULL, &P.dsl) != VK_SUCCESS) goto fail;
    VkPipelineLayoutCreateInfo li = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1,
                                     .pSetLayouts = &P.dsl, .pushConstantRangeCount = 1, .pPushConstantRanges = &pr};
    if (vkCreatePipelineLayout(d, &li, NULL, &P.pl) != VK_SUCCESS || vkCreateSampler(d, &si, NULL, &P.samp) != VK_SUCCESS ||
        vkCreateShaderModule(d, &mi, NULL, &m) != VK_SUCCESS)
        goto fail;
    VkComputePipelineCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
                                      .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                                                .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = m, .pName = "main"},
                                      .layout = P.pl};
    VkResult r = vkCreateComputePipelines(d, VK_NULL_HANDLE, 1, &ci, NULL, &P.pipe);
    vkDestroyShaderModule(d, m, NULL);
    if (r == VK_SUCCESS) return P.ok = 1;
fail:
    rt_log("upscaler: its converting pass could not be set up: FSR 1 instead");
    return 0;
}

static void convert(VkExec *ex, VkImageView src, VkImageView dst, uint32_t w, uint32_t h, int how) {
    VkDescriptorImageInfo ii[2] = {{P.samp, src, VK_IMAGE_LAYOUT_GENERAL}, {VK_NULL_HANDLE, dst, VK_IMAGE_LAYOUT_GENERAL}};
    VkWriteDescriptorSet wr[2];
    for (uint32_t i = 0; i < 2; i++)
        wr[i] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = i, .descriptorCount = 1,
                                       .descriptorType = i ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE
                                                           : VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                                       .pImageInfo = &ii[i]};
    const int32_t pc[4] = {(int32_t)w, (int32_t)h, how};
    vkCmdBindPipeline(ex->cb, VK_PIPELINE_BIND_POINT_COMPUTE, P.pipe);
    rec_push(vk_pipeline_push_fn(), ex->cb, VK_PIPELINE_BIND_POINT_COMPUTE, P.pl, 0, 2, wr);
    vkCmdPushConstants(ex->cb, P.pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, pc);
    vkCmdDispatch(ex->cb, (w + 7) / 8, (h + 7) / 8, 1);
    ex->recorded++;
    vk_exec_barrier(ex);
}

// ---- a frame

static int ready(uint32_t rw, uint32_t rh, int hdr) {
    int never = 0, by;
    if (S.want == DLSS) {
        by = vk_dlss_open() ? DLSS : 0, never = !by;
    } else {
        by = vk_ffx_upscale_open(vk_ctx(), S.want, rw, rh, S.w, S.h, hdr, &never);
        if (by) {
            fsr3_close(), S.built_in = 0;
        } else if (never || S.built_in) {   // no DLLs, or they came while the game runs and are still being set up
            const int r = fsr3_open(S.w, S.h);
            S.built_in = r >= 0, never = r < 0;
            if (r > 0) by = BUILT_IN;
        }
    }
    __atomic_store_n(&none, never, __ATOMIC_RELAXED);
    return by;
}

// TOTK_UPSCALE_MASK=0: no mask; 1: one for FSR 4 too, where AMD's file says that it reads it. For comparisons.
static int wants_mask(int by) {
    static int set = -1;   // 0, 1, or 2: not given
    if (set < 0) {
        const char *e = cfg_env("TOTK_UPSCALE_MASK");
        set = !e || !*e ? 2 : strcmp(e, "0") != 0;
    }
    return set && (by == BUILT_IN || ((by == 3 || (by == 4 && set == 1)) && vk_ffx_upscale_takes_mask()));
}

// This frame's mask from its picture and the last one's, or NULL.
static const VkInputImage *mask_of(VkExec *ex, const VkFrameInputs *in, int linear, VkInputImage *out) {
    const uint32_t w = in->depth.w, h = in->depth.h;
    if (S.mw != w || S.mh != h) drop(&S.mask), S.mw = w, S.mh = h;
    if (!S.mask.image && !make(ex->cb, &S.mask, MASK, w, h)) return NULL;
    const VkUpscaleMask m = {.color = S.in[S.at].view, .last = S.in[!S.at].view, .motion = in->motion.view, .mask = S.mask.view,
                             .w = w, .h = h, .last_w = S.rw, .last_h = S.rh, .linear = linear};
    if (!vk_upscale_mask_record(ex->cb, &m)) return NULL;
    ex->recorded++;
    vk_exec_barrier(ex);
    *out = (VkInputImage){S.mask.image, S.mask.view, MASK, VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, w, h};
    return out;
}

static int built_in(VkExec *ex, const VkFrameInputs *in, const VkInputImage *color, const VkInputImage *out,
                    const VkInputImage *mask, float ms, int reset) {
    const Fsr3Frame f = {.color = color->image, .color_format = color->format, .color_w = color->w, .color_h = color->h,
                         .depth = in->depth.image, .mv = in->motion.image, .reactive = mask ? mask->image : VK_NULL_HANDLE,
                         .out = out->image, .w = in->depth.w, .h = in->depth.h, .ow = out->w, .oh = out->h,
                         .jx = in->jitter[0], .jy = in->jitter[1], .near_m = in->near_z, .far_m = in->far_z, .fov_y = in->fov_y,
                         .dt_ms = ms, .reset = reset, .fence = ex->fence};
    return fsr3_dispatch(ex->cb, &f);
}

int vk_upscale_record(VkExec *ex, const VkFrameInputs *in, VkImage depth, const VkTexImage *src, const VkTexImage *dst) {
    const uint32_t rw = in->depth.w, rh = in->depth.h, w = dst->width, h = dst->height;
    if (!S.want || src->width != rw || src->height != rh || rw > w || rh > h || rw * 3 < w || rh * 3 < h || src->samples > 1 ||
        !(src->usage & VK_IMAGE_USAGE_SAMPLED_BIT) || !(dst->usage & VK_IMAGE_USAGE_TRANSFER_DST_BIT) || !pipe_init())
        return 0;
    const int hdr = src->format == VK_FORMAT_B10G11R11_UFLOAT_PACK32;
    // While a scene loads, the game goes through several output sizes. FSR 4 can only be set up for a few, so the size has
    // to be the shown picture's. Should the two differ in play after all, one that stays is good enough.
    const uint64_t now = plat_now_ns();
    if (S.w0 != w || S.h0 != h) S.w0 = w, S.h0 = h, S.since = now;
    const int shown = __atomic_load_n(&vk_present_picture, __ATOMIC_RELAXED) == ((uint64_t)w << 32 | h);
    if ((w != S.w || h != S.h) && now - S.since < (shown ? 100000000ull : 5000000000ull)) return S.frame = 0, 0;
    if (S.w != w || S.h != h) drop(&S.in[0]), drop(&S.in[1]), drop(&S.out), drop(&S.lin), S.w = w, S.h = h, S.frame = 0;
    int by = ready(rw, rh, hdr);
    if (!by) return S.frame = 0, 0;
    const int linear = hdr || by == BUILT_IN;
    const uint32_t iw = by == DLSS ? rw : w, ih = by == DLSS ? rh : h;
    if (S.iw != iw || S.ih != ih) drop(&S.in[0]), drop(&S.in[1]), S.iw = iw, S.ih = ih;
    const int masked = wants_mask(by);
    if (masked) S.at = !S.at;   // the last frame's picture stays
    Img *pic = &S.in[S.at];
    vk_exec_barrier(ex);   // the game's writes are visible, and the last frame is done with our images
    if ((!pic->image && !make(ex->cb, pic, F16, iw, ih)) || (!S.out.image && !make(ex->cb, &S.out, F16, w, h)) ||
        (!linear && !S.lin.image && !make(ex->cb, &S.lin, F16, w, h))) {
        static int said;
        if (!said++) rt_log("upscaler: no memory for its %ux%u images: FSR 1 instead", w, h);
        return S.frame = 0, 0;
    }
    vk_texture_lock();   // against the destruction of the game's image; once its view exists that waits for this submission
    VkImageView sv = vk_exec_target_view(src, src->format, VK_IMAGE_VIEW_TYPE_2D, VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1, 0);
    vk_texture_unlock();
    ex->recorded++;
    convert(ex, sv, pic->view, rw, rh, linear ? 0 : 1);
    S.holds[S.at] = in->frame;

    // FSR keeps its history over a change of the render size (its contexts are made for a changing one). DLSS is set up
    // anew for each.
    const int follows = S.frame && in->frame <= S.frame + 2 && S.by == by && S.hdr == hdr &&
                        (by != DLSS || (S.rw == rw && S.rh == rh));
    const int reset = in->reset || !follows;
    const float ms = follows ? fminf(fmaxf((float)(now - S.ns) / 1e6f, 1), 100) : 16.7f;
    const VkImageUsageFlags use = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    const VkInputImage color = {pic->image, pic->view, F16, use, iw, ih}, out = {S.out.image, S.out.view, F16, use, w, h};
    VkInputImage mi;
    const VkInputImage *mask = masked && !reset && S.in[!S.at].image && S.holds[!S.at] == S.frame ? mask_of(ex, in, linear, &mi) : NULL;
    rec_drain();   // they record into the command buffer on this thread
    int ok = by == DLSS ? vk_dlss_upscale(ex->cb, ex->fence, in, &color, &out, hdr, reset)
             : by == BUILT_IN ? built_in(ex, in, &color, &out, mask, ms, reset)
                              : vk_ffx_upscale_record(ex->cb, ex->fence, in, &color, &out, mask, ms, reset);
    vk_exec_draw_new_cb();   // the game's next draws and dispatches bind their own state again
    ex->dirty = VK_EXEC_DIRTY_ALL;
    ex->recorded++;
    vk_exec_barrier(ex);
    if (!ok) return S.frame = 0, 0;
    if (!linear) convert(ex, S.out.view, S.lin.view, w, h, 2);
    VkImageBlit r = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .srcOffsets = {{0, 0, 0}, {(int32_t)w, (int32_t)h, 1}},
                     .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .dstOffsets = {{0, 0, 0}, {(int32_t)w, (int32_t)h, 1}}};
    vkCmdBlitImage(ex->cb, linear ? S.out.image : S.lin.image, VK_IMAGE_LAYOUT_GENERAL, dst->image, VK_IMAGE_LAYOUT_GENERAL, 1, &r,
                   VK_FILTER_NEAREST);
    ex->recorded++;
    vk_exec_barrier(ex);
    vk_exec_draw_new_cb();
    ex->dirty = VK_EXEC_DIRTY_ALL;

    if (S.rw != rw || S.rh != rh || S.by != by || S.hdr != hdr || !S.done)
        rt_log("upscaler: %s%s %ux%u -> %ux%u%s%s%s", by == DLSS ? "DLSS" : by == 4 ? "FSR 4" : "FSR 3",
               rw == w ? " as anti-aliasing at" : "", rw, rh, w, h, hdr ? " HDR" : "",
               by == BUILT_IN ? ", built in" : by == DLSS ? "" : ", AMD's file", masked ? ", with a mask" : "");
    S.frame = in->frame, S.ns = now, S.depth = depth, S.rw = rw, S.rh = rh, S.by = by, S.hdr = hdr;
    __atomic_store_n(&active, in->frame << 3 | (uint64_t)(by == BUILT_IN ? 3 : by), __ATOMIC_RELAXED);
    S.resets += (uint64_t)reset;
    if (++S.done % 3600 == 0)
        rt_log("upscaler: %llu frames, %llu without a history", (unsigned long long)S.done, (unsigned long long)S.resets);
    return 1;
}

void vk_upscale_release(void) {
    VkCtx *c = vk_ctx();
    if (!c) return;
    vk_ffx_upscale_release();
    fsr3_release();
    vk_upscale_mask_release();
    Img *all[] = {&S.in[0], &S.in[1], &S.out, &S.lin, &S.mask};
    for (int i = 0; i < 5; i++) {
        if (all[i]->view) vkDestroyImageView(c->device, all[i]->view, NULL);
        if (all[i]->image) vmaDestroyImage(c->vma, all[i]->image, all[i]->alloc);
    }
    if (P.pipe) vkDestroyPipeline(c->device, P.pipe, NULL);
    if (P.pl) vkDestroyPipelineLayout(c->device, P.pl, NULL);
    if (P.dsl) vkDestroyDescriptorSetLayout(c->device, P.dsl, NULL);
    if (P.samp) vkDestroySampler(c->device, P.samp, NULL);
    memset(&S, 0, sizeof S), memset(&P, 0, sizeof P);
    P.ok = -1;
}
