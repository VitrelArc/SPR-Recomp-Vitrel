// The temporal upscalers of Splatoon Raiders' 3D scene (vk_upscale.h). AMD's FSR 3 and 4 are called in vk_ffx_upscale.c,
// NVIDIA's DLSS in vk_dlss.c; the depth, motion vectors and camera come from vk_frame_inputs.c. This file picks one, keeps
// the images around it and decides the jitter.
//
// The picture is taken right after the tone mapping, before the game's own anti-aliasing and upscaling passes: what those
// blend can no longer be told apart by a history. In SDR it is sRGB-encoded for the upscaler, in the game's HDR mode it is
// linear and goes above 1. The upscaler works on images of our own only, as large as the output, so that the game may
// change its render size (it does while loading) or free its images at any time.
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

#define F16 VK_FORMAT_R16G16B16A16_SFLOAT
enum { DLSS = 5 };

typedef struct { VkImage image; VmaAllocation alloc; VkImageView view; } Img;

static struct {
    unsigned seen;              // cfg_version of the setting read, + 1
    int want;                   // 0 none, 3, 4, DLSS
    Img in, out, lin;           // the picture for the upscaler, its result, the result decoded
    uint32_t w, h;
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
    unsigned v = cfg_version() + 1;
    if (S.seen == v) return;
    S.seen = v;
    const char *s = strcmp(rt_game_target, "raiders") ? "" : cfg_value("TOTK_RAIDERS_UPSCALER");
    int want = !strcmp(s, "fsr3") ? 3 : !strcmp(s, "fsr4") ? 4 : !strcmp(s, "dlss") ? DLSS : 0;
    if (want == S.want) return;
    S.want = want, S.frame = 0;   // another one starts without a history
    __atomic_store_n(&none, 0, __ATOMIC_RELAXED);
    vk_frame_inputs_want(VK_INPUTS_UPSCALER, want != 0);
    if (want < 3 || want == DLSS) vk_ffx_upscale_close(vk_ctx());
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

static int make(VkCommandBuffer cb, Img *i, uint32_t w, uint32_t h) {
    VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = F16,
                            .extent = {w, h, 1}, .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
                            .tiling = VK_IMAGE_TILING_OPTIMAL,
                            .usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                                     VK_IMAGE_USAGE_TRANSFER_DST_BIT};   // DST: tests/ngx_stand_in.c
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    if (vmaCreateImage(vk_ctx()->vma, &ci, &ai, &i->image, &i->alloc, NULL) != VK_SUCCESS) return i->image = VK_NULL_HANDLE, 0;
    const VkImageSubresourceRange rg = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VkImageViewCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = i->image,
                                .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = F16, .subresourceRange = rg};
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
    if (S.want == DLSS) by = vk_dlss_open() ? DLSS : 0, never = !by;
    else by = vk_ffx_upscale_open(vk_ctx(), S.want, rw, rh, S.w, S.h, hdr, &never);
    __atomic_store_n(&none, never, __ATOMIC_RELAXED);
    return by;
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
    if (S.w != w || S.h != h) drop(&S.in), drop(&S.out), drop(&S.lin), S.w = w, S.h = h, S.frame = 0;
    int by = ready(rw, rh, hdr);
    if (!by) return S.frame = 0, 0;
    vk_exec_barrier(ex);   // the game's writes are visible, and the last frame is done with our images
    if ((!S.in.image && !make(ex->cb, &S.in, w, h)) || (!S.out.image && !make(ex->cb, &S.out, w, h)) ||
        (!hdr && !S.lin.image && !make(ex->cb, &S.lin, w, h))) {
        static int said;
        if (!said++) rt_log("upscaler: no memory for its %ux%u images: FSR 1 instead", w, h);
        return S.frame = 0, 0;
    }
    vk_texture_lock();   // against the destruction of the game's image; once its view exists that waits for this submission
    VkImageView sv = vk_exec_target_view(src, src->format, VK_IMAGE_VIEW_TYPE_2D, VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1, 0);
    vk_texture_unlock();
    ex->recorded++;
    convert(ex, sv, S.in.view, rw, rh, hdr ? 0 : 1);

    // FSR keeps its history over a change of the render size (its contexts are made for a changing one). DLSS is set up
    // anew for each.
    const int follows = S.frame && in->frame <= S.frame + 2 && S.by == by && S.hdr == hdr &&
                        (by != DLSS || (S.rw == rw && S.rh == rh));
    const int reset = in->reset || !follows;
    const float ms = follows ? fminf(fmaxf((float)(now - S.ns) / 1e6f, 1), 100) : 16.7f;
    const VkImageUsageFlags use = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    const VkInputImage color = {S.in.image, S.in.view, F16, use, w, h}, out = {S.out.image, S.out.view, F16, use, w, h};
    rec_drain();   // they record into the command buffer on this thread
    int ok = by == DLSS ? vk_dlss_upscale(ex->cb, ex->fence, in, &color, &out, hdr, reset)
                        : vk_ffx_upscale_record(ex->cb, in, &color, &out, ms, reset);
    vk_exec_draw_new_cb();   // the game's next draws and dispatches bind their own state again
    ex->dirty = VK_EXEC_DIRTY_ALL;
    ex->recorded++;
    vk_exec_barrier(ex);
    if (!ok) return S.frame = 0, 0;
    if (!hdr) convert(ex, S.out.view, S.lin.view, w, h, 2);
    VkImageBlit r = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .srcOffsets = {{0, 0, 0}, {(int32_t)w, (int32_t)h, 1}},
                     .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .dstOffsets = {{0, 0, 0}, {(int32_t)w, (int32_t)h, 1}}};
    vkCmdBlitImage(ex->cb, hdr ? S.out.image : S.lin.image, VK_IMAGE_LAYOUT_GENERAL, dst->image, VK_IMAGE_LAYOUT_GENERAL, 1, &r,
                   VK_FILTER_NEAREST);
    ex->recorded++;
    vk_exec_barrier(ex);
    vk_exec_draw_new_cb();
    ex->dirty = VK_EXEC_DIRTY_ALL;

    if (S.rw != rw || S.rh != rh || S.by != by || S.hdr != hdr || !S.done)
        rt_log("upscaler: %s%s %ux%u -> %ux%u%s", by == DLSS ? "DLSS" : by == 4 ? "FSR 4" : "FSR 3",
               rw == w ? " as anti-aliasing at" : "", rw, rh, w, h, hdr ? " HDR" : "");
    S.frame = in->frame, S.ns = now, S.depth = depth, S.rw = rw, S.rh = rh, S.by = by, S.hdr = hdr;
    __atomic_store_n(&active, in->frame << 3 | (uint64_t)by, __ATOMIC_RELAXED);
    S.resets += (uint64_t)reset;
    if (++S.done % 3600 == 0)
        rt_log("upscaler: %llu frames, %llu without a history", (unsigned long long)S.done, (unsigned long long)S.resets);
    return 1;
}

void vk_upscale_release(void) {
    VkCtx *c = vk_ctx();
    if (!c) return;
    vk_ffx_upscale_release(c);
    Img *all[] = {&S.in, &S.out, &S.lin};
    for (int i = 0; i < 3; i++) {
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
