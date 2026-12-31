// AMD's FSR upscaling (vk_ffx_upscale.h): the calls into AMD's FidelityFX DLLs. Their headers are in third_party/ffx_api
// (MIT); the DLLs are not part of this project.
//
// A context is made for one output size and takes every render size up to it, because the game draws its first frames after
// loading much smaller and a new context costs a pause and the history. As in vk_ffx.c contexts of version 4 are kept until
// the program ends: destroying AMD's version 4 frame generation corrupts the heap with driver 26.11.2, and the upscaler
// comes from the same provider.
#include "vk_ffx_upscale.h"

#include <stdio.h>
#include <string.h>

#include "host.h"
#include "platform/platform.h"
#include "vendor_files.h"

#ifdef _WIN32
#include "vk_ffx_api.h"
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunknown-pragmas"
#include "third_party/ffx_api/upscalers/include/ffx_upscale.h"
#pragma clang diagnostic pop

#define FSR4_MAX 4

// One context and what its creation was described with: AMD keeps the pointers, so the structs live as long as it does.
typedef struct {
    ffxContext ctx;
    int ready, hdr, mask;   // mask: it reads one
    uint32_t w, h;
    struct ffxCreateContextDescUpscale desc;
    struct ffxCreateContextDescUpscaleVersion ver;
    struct ffxCreateBackendVKDesc vk;
    struct ffxOverrideVersion pick;
} Context;

static struct {
    const FfxApi *api;
    int loaded;              // the DLLs were looked for: 1 found, -1 not
    unsigned downloads;      // vendor_files_generation at that time
    uint64_t id[5];          // AMD's id of versions 3 and 4; 0: not here, or it failed
    char name[5][32];
    Context v3, v4[FSR4_MAX], *cur;
    int cur_v, said;         // said: bits of the reasons already logged
    uint64_t last3;          // the submission of version 3's last dispatch
    // the thread that loads and creates: while busy, everything above except cur belongs to it
    PlatThread *thread;
    volatile int32_t busy;
    VkCtx *c;
    int want, hdr;
    uint32_t w, h, rw, rh;
} U;
enum { SAY_NO4 = 1, SAY_NONE = 2, SAY_FULL = 4 };

static void amd_says(uint32_t type, const wchar_t *text) { rt_log("upscaler: fsr: AMD says (%u): %ls", type, text); }

static int load(void) {
    U.api = vk_ffx_api(L"amd_fidelityfx_upscaler_vk.dll", "upscaler: fsr");
    if (!U.api) return 0;
    if (!vk_ffx_versions(U.api, U.c, FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE, U.id, U.name)) {
        rt_log("upscaler: fsr: no upscaling for this GPU in AMD's DLL");
        return 0;
    }
    rt_log("upscaler: fsr: AMD's DLL has FSR 3: %s, FSR 4: %s", U.id[3] ? U.name[3] : "no", U.id[4] ? U.name[4] : "not for this GPU");
    return 1;
}

static int pick(int want) { return want == 4 && U.id[4] ? 4 : U.id[3] ? 3 : 0; }

static int fits(const Context *x, uint32_t w, uint32_t h, int hdr) { return x->ready && x->w == w && x->h == h && x->hdr == hdr; }

static int dispatch(Context *x, VkCommandBuffer cb, const VkFrameInputs *in, const VkInputImage *color, const VkInputImage *out,
                    const VkInputImage *mask, float ms, int reset, ffxReturnCode_t *r) {
    const uint32_t ro = FFX_API_RESOURCE_USAGE_READ_ONLY, f16 = FFX_API_SURFACE_FORMAT_R16G16B16A16_FLOAT;
    struct ffxDispatchDescUpscale d = {
        .header.type = FFX_API_DISPATCH_DESC_TYPE_UPSCALE, .commandList = cb,
        .color = vk_ffx_image(color->image, f16, color->w, color->h, ro),
        .depth = vk_ffx_image(in->depth.image, FFX_API_SURFACE_FORMAT_R32_FLOAT, in->depth.w, in->depth.h, ro),
        .motionVectors = vk_ffx_image(in->motion.image, FFX_API_SURFACE_FORMAT_R16G16_FLOAT, in->motion.w, in->motion.h, ro),
        .output = vk_ffx_image(out->image, f16, out->w, out->h, FFX_API_RESOURCE_USAGE_UAV),
        .jitterOffset = {in->jitter[0], in->jitter[1]}, .motionVectorScale = {1, 1},
        .renderSize = {in->depth.w, in->depth.h}, .upscaleSize = {x->w, x->h}, .frameTimeDelta = ms, .preExposure = 1,
        .reset = reset != 0, .cameraNear = in->near_z, .cameraFar = in->far_z, .cameraFovAngleVertical = in->fov_y,
        .viewSpaceToMetersFactor = 1, .flags = x->hdr ? 0 : FFX_UPSCALE_FLAG_NON_LINEAR_COLOR_SRGB};
    if (mask) d.reactive = vk_ffx_image(mask->image, FFX_API_SURFACE_FORMAT_R8_UNORM, mask->w, mask->h, ro);
    *r = U.api->dispatch(&x->ctx, &d.header);
    return *r == FFX_API_RETURN_OK;
}

// A first frame of nothing, on the worker: AMD's FSR 4 makes its pipelines in the first dispatch of a context, which holds
// that thread for about 2 seconds even when the driver has them cached. On the replay thread the game would stand still.
static void first_run(Context *x, uint32_t rw, uint32_t rh) {
    VkDevice d = U.c->device;
    const struct { VkFormat f; uint32_t w, h; } k[4] = {{VK_FORMAT_R16G16B16A16_SFLOAT, x->w, x->h}, {VK_FORMAT_R32_SFLOAT, rw, rh},
                                                        {VK_FORMAT_R16G16_SFLOAT, rw, rh}, {VK_FORMAT_R16G16B16A16_SFLOAT, x->w, x->h}};
    VkImage im[4] = {0};
    VkDeviceMemory mem = VK_NULL_HANDLE;
    VkCommandPool pool = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    VkCommandBuffer cb;
    VkDeviceSize at[4], size = 0;
    uint32_t types = ~0u;
    int ok = 1;
    for (int i = 0; i < 4 && ok; i++) {
        VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = k[i].f,
                                .extent = {k[i].w, k[i].h, 1}, .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
                                .tiling = VK_IMAGE_TILING_OPTIMAL,
                                .usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT};
        if (!(ok = vkCreateImage(d, &ci, NULL, &im[i]) == VK_SUCCESS)) break;
        VkMemoryRequirements q;
        vkGetImageMemoryRequirements(d, im[i], &q);
        at[i] = (size + q.alignment - 1) / q.alignment * q.alignment, size = at[i] + q.size, types &= q.memoryTypeBits;
    }
    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties(U.c->phys, &mp);
    uint32_t t = 0;
    while (t < mp.memoryTypeCount && !(types >> t & 1 && mp.memoryTypes[t].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) t++;
    VkMemoryAllocateInfo mi = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = size, .memoryTypeIndex = t};
    ok = ok && t < mp.memoryTypeCount && vkAllocateMemory(d, &mi, NULL, &mem) == VK_SUCCESS;
    for (int i = 0; i < 4 && ok; i++) ok = vkBindImageMemory(d, im[i], mem, at[i]) == VK_SUCCESS;
    VkCommandPoolCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .queueFamilyIndex = U.c->gfx_family};
    VkFenceCreateInfo fi = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    ok = ok && vkCreateCommandPool(d, &pi, NULL, &pool) == VK_SUCCESS && vkCreateFence(d, &fi, NULL, &fence) == VK_SUCCESS;
    VkCommandBufferAllocateInfo ca = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = pool, .commandBufferCount = 1};
    VkCommandBufferBeginInfo bi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    ok = ok && vkAllocateCommandBuffers(d, &ca, &cb) == VK_SUCCESS && vkBeginCommandBuffer(cb, &bi) == VK_SUCCESS;
    ffxReturnCode_t r = FFX_API_RETURN_OK;
    if (ok) {
        const VkImageSubresourceRange rg = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        VkMemoryBarrier2 all = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                                .srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT, .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                                .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT};
        VkImageMemoryBarrier2 b[4];
        for (int i = 0; i < 4; i++)
            b[i] = (VkImageMemoryBarrier2){.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2, .dstStageMask = all.dstStageMask,
                                           .dstAccessMask = all.dstAccessMask, .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                                           .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                           .image = im[i], .subresourceRange = rg};
        VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .imageMemoryBarrierCount = 4, .pImageMemoryBarriers = b};
        vkCmdPipelineBarrier2(cb, &di);
        const VkClearColorValue half = {.float32 = {0.5f}}, zero = {0};
        for (int i = 0; i < 4; i++) vkCmdClearColorImage(cb, im[i], VK_IMAGE_LAYOUT_GENERAL, i == 1 ? &half : &zero, 1, &rg);
        di = (VkDependencyInfo){.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &all};
        vkCmdPipelineBarrier2(cb, &di);
        const VkFrameInputs in = {.depth = {.image = im[1], .w = rw, .h = rh}, .motion = {.image = im[2], .w = rw, .h = rh},
                                  .near_z = 0.1f, .far_z = 1000, .fov_y = 1};
        const VkInputImage color = {.image = im[0], .w = x->w, .h = x->h}, out = {.image = im[3], .w = x->w, .h = x->h};
        dispatch(x, cb, &in, &color, &out, NULL, 16.7f, 1, &r);
        ok = vkEndCommandBuffer(cb) == VK_SUCCESS;
        VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb};
        if (ok) {   // also after a refusal: what AMD's code did record belongs to the state it keeps
            vk_queue_lock();
            ok = vkQueueSubmit(U.c->gfx_queue, 1, &si, fence) == VK_SUCCESS;
            vk_queue_unlock();
        }
        if (ok) vkWaitForFences(d, 1, &fence, VK_TRUE, UINT64_MAX);
    }
    if (!ok || r != FFX_API_RETURN_OK) rt_log("upscaler: fsr: no run ahead (%u): the first frame with it may take long", (unsigned)r);
    if (fence) vkDestroyFence(d, fence, NULL);
    if (pool) vkDestroyCommandPool(d, pool, NULL);
    for (int i = 0; i < 4; i++)
        if (im[i]) vkDestroyImage(d, im[i], NULL);
    if (mem) vkFreeMemory(d, mem, NULL);
}

// Whether the context reads a mask. AMD's files answer that since version 4; an older file of version 3 reads one.
static int reads_mask(Context *x, int v) {
    struct ffxQueryDescUpscaleGetResourceRequirements q = {.header = {FFX_API_QUERY_DESC_TYPE_UPSCALE_GET_RESOURCE_REQUIREMENTS, NULL}};
    ffxReturnCode_t r = U.api->query(&x->ctx, &q.header);
    int yes = r == FFX_API_RETURN_OK ? ((q.required_resources | q.optional_resources) & FFX_API_QUERY_RESOURCE_INPUT_REACTIVEMASK) != 0 : v == 3;
    rt_log("upscaler: fsr: FSR %s %s a mask of what moves without motion vectors%s", U.name[v], yes ? "reads" : "does not read",
           r == FFX_API_RETURN_OK ? "" : " (assumed)");
    return yes;
}

static void worker(void *arg) {
    (void)arg;
    if (!U.loaded) U.loaded = load() ? 1 : -1;
    int v = U.loaded > 0 ? pick(U.want) : 0;
    Context *x = v == 3 ? &U.v3 : NULL;
    for (int i = 0; v == 4 && i < FSR4_MAX && !x; i++)
        if (!U.v4[i].ctx) x = &U.v4[i];
    if (x && !x->ctx) {
        *x = (Context){.w = U.w, .h = U.h, .hdr = U.hdr};
        x->desc = (struct ffxCreateContextDescUpscale){
            .header = {FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE, &x->ver.header},
            .flags = FFX_UPSCALE_ENABLE_DYNAMIC_RESOLUTION | FFX_UPSCALE_ENABLE_AUTO_EXPOSURE |
                     (U.hdr ? FFX_UPSCALE_ENABLE_HIGH_DYNAMIC_RANGE : FFX_UPSCALE_ENABLE_NON_LINEAR_COLORSPACE),
            .maxRenderSize = {U.w, U.h}, .maxUpscaleSize = {U.w, U.h}, .fpMessage = amd_says};
        x->ver = (struct ffxCreateContextDescUpscaleVersion){
            .header = {FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE_VERSION, &x->vk.header}, .version = FFX_UPSCALER_VERSION};
        x->vk = (struct ffxCreateBackendVKDesc){.header = {FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_VK, &x->pick.header},
                                                .deviceContext = {U.c->device, U.c->phys, vkGetDeviceProcAddr}};
        x->pick = (struct ffxOverrideVersion){.header = {FFX_API_DESC_TYPE_OVERRIDE_VERSION, NULL}, .versionId = U.id[v]};
        uint64_t t0 = plat_now_ns();
        ffxReturnCode_t r = U.api->create(&x->ctx, &x->desc.header, NULL);
        if (r == FFX_API_RETURN_OK) {
            first_run(x, U.rw, U.rh);
            x->mask = reads_mask(x, v);
            x->ready = 1;
            rt_log("upscaler: fsr: FSR %s ready for %ux%u%s (%.1f s)", U.name[v], x->w, x->h, x->hdr ? " HDR" : "",
                   (double)(plat_now_ns() - t0) / 1e9);
        } else {
            rt_log("upscaler: fsr: FSR %s could not be set up for %ux%u (%u): off for this session", U.name[v], x->w, x->h, (unsigned)r);
            x->ctx = NULL;
            U.id[v] = 0;
        }
    }
    __atomic_store_n(&U.busy, 0, __ATOMIC_RELEASE);
}

static int busy(void) {
    if (__atomic_load_n(&U.busy, __ATOMIC_ACQUIRE)) return 1;
    if (U.thread) plat_thread_join(U.thread), U.thread = NULL;
    return 0;
}

// Frees version 3. 0: the GPU is not done with its last dispatch, which may even be in the command buffer still being
// recorded; the caller tries again later. idle: the device is.
static int drop3(int idle) {
    if (!U.v3.ctx) return 1;
    if (!idle && vk_sync_fence_done() < U.last3) return 0;
    if (U.cur == &U.v3) U.cur = NULL, U.cur_v = 0;
    U.api->destroy(&U.v3.ctx, NULL);
    memset(&U.v3, 0, sizeof U.v3);
    return 1;
}

static int use(Context *x, int v) {
    U.cur = x, U.cur_v = v;
    return v;
}

int vk_ffx_upscale_open(VkCtx *c, int want, uint32_t rw, uint32_t rh, uint32_t w, uint32_t h, int hdr, int *never) {
    *never = 0;
    U.cur = NULL, U.cur_v = 0;
    if (busy()) return 0;
    if (U.downloads != vendor_files_generation()) {   // the menu has fetched the files: look again
        U.downloads = vendor_files_generation();
        if (U.loaded < 0) U.loaded = 0, U.said = 0;
    }
    hdr = hdr != 0;
    int v = want;
    if (U.loaded) {
        v = pick(want);
        if (v && v != want && !(U.said & SAY_NO4)) U.said |= SAY_NO4, rt_log("upscaler: fsr: FSR 4 is not available here: FSR 3 instead");
    }
    if (v == 4) {
        int free4 = 0;
        for (int i = 0; i < FSR4_MAX; i++) {
            if (fits(&U.v4[i], w, h, hdr)) {
                drop3(0);
                return use(&U.v4[i], 4);
            }
            free4 |= !U.v4[i].ctx;
        }
        if (!free4) {
            if (!(U.said & SAY_FULL)) U.said |= SAY_FULL, rt_log("upscaler: fsr: %d picture sizes or formats with FSR 4 so far: FSR 3 for further ones", FSR4_MAX);
            v = want = U.id[3] ? 3 : 0;
        }
    }
    if (!v) {
        if (!(U.said & SAY_NONE)) U.said |= SAY_NONE, rt_log("upscaler: fsr: AMD's files cannot be used here");
        drop3(0);
        *never = 1;
        return 0;
    }
    if (v == 3 && fits(&U.v3, w, h, hdr)) return use(&U.v3, 3);
    if (!drop3(0)) return 0;   // another size or format, or version 4 takes its place
    U.c = c, U.want = want, U.rw = rw, U.rh = rh, U.w = w, U.h = h, U.hdr = hdr;
    U.busy = 1;
    U.thread = plat_thread_new(worker, NULL, "fsr upscaler");
    if (!U.thread) U.busy = 0, U.loaded = -1, U.id[3] = U.id[4] = 0;
    return 0;
}

int vk_ffx_upscale_record(VkCommandBuffer cb, uint64_t fence, const VkFrameInputs *in, const VkInputImage *color, const VkInputImage *out,
                          const VkInputImage *mask, float ms, int reset) {
    Context *x = U.cur;
    if (!x) return 0;
    ffxReturnCode_t r;
    if (U.cur_v == 3) U.last3 = fence;
    if (dispatch(x, cb, in, color, out, x->mask ? mask : NULL, ms, reset, &r)) return 1;
    rt_log("upscaler: fsr: FSR %s failed (%u): off for this session", U.name[U.cur_v], (unsigned)r);
    U.id[U.cur_v] = 0;   // the next vk_ffx_upscale_open takes another version, or none
    U.cur = NULL, U.cur_v = 0;
    return 0;
}

int vk_ffx_upscale_takes_mask(void) { return U.cur && U.cur->mask; }

void vk_ffx_upscale_close(void) {
    U.cur = NULL, U.cur_v = 0;
    if (!busy()) drop3(0);
}

void vk_ffx_upscale_release(void) {
    if (U.thread) plat_thread_join(U.thread), U.thread = NULL;
    U.cur = NULL, U.cur_v = 0;
    drop3(1);
    memset(U.v4, 0, sizeof U.v4);   // left alone, see the top; the device they belong to goes now
}

#else   // AMD ships the DLLs for Windows only

int vk_ffx_upscale_open(VkCtx *c, int want, uint32_t rw, uint32_t rh, uint32_t w, uint32_t h, int hdr, int *never) {
    static int said;
    (void)c, (void)want, (void)rw, (void)rh, (void)w, (void)h, (void)hdr;
    if (!said) said = 1, rt_log("upscaler: fsr: AMD's files are for Windows only");
    *never = 1;
    return 0;
}
int vk_ffx_upscale_record(VkCommandBuffer cb, uint64_t fence, const VkFrameInputs *in, const VkInputImage *color, const VkInputImage *out,
                          const VkInputImage *mask, float ms, int reset) {
    (void)cb, (void)fence, (void)in, (void)color, (void)out, (void)mask, (void)ms, (void)reset;
    return 0;
}
int vk_ffx_upscale_takes_mask(void) { return 0; }
void vk_ffx_upscale_close(void) {}
void vk_ffx_upscale_release(void) {}
#endif
