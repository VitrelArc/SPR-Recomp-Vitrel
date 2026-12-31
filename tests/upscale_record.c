// What runtime/vk_upscale.c does around the upscalers, without the game: which one runs, the sizes and colours each is given,
// changes of the render size, the picture's format and the setting while it runs, and the way back when AMD's DLLs or
// NVIDIA's core are not there. DLSS is tests/ngx_stand_in.c, which checks what it is handed. The pictures are of one colour: how
// good an upscaler is belongs to tests/ffx_upscale.c. Built and run by upscale_record_test.py.
//
//   upscale_record dlss | dlss-none | built-in | dlls | late     (the files each needs are put next to it by the script)
#define VK_REC_IMPL   // the plain vkCmd* calls: there is no recorder thread here (vk_rec.h)
#include <stdio.h>
#include <string.h>

#include "vk_ffx_api.h"
#include "gfx.h"
#include "platform/platform.h"
#include "vk_upscale.h"
#include "ffx_device.h"

// ---- what the tested files take from the runtime
const char rt_game_target[] = "raiders";
GfxStats gfx_counters;
uint64_t vk_present_picture;
static VkCtx ctx;
static uint64_t fence_now, fence_done;   // of the frame being recorded, and of the last one the GPU is done with
static const char *mid_frame;            // a setting chosen after the upscaling is recorded, before the frame is submitted
static const char *setting = "fsr1";
static unsigned settings, downloads;
static int wanted;
VkCtx *vk_ctx(void) { return &ctx; }
unsigned cfg_version(void) { return settings; }
const char *cfg_value(const char *name) { return !strcmp(name, "TOTK_RAIDERS_UPSCALER") ? setting : "fsr"; }
const char *cfg_env(const char *name) { (void)name; return NULL; }
unsigned vendor_files_generation(void) { return downloads; }
void vk_frame_inputs_want(int who, int on) { (void)who, wanted = on; }
uint64_t vk_sync_fence_done(void) { return fence_done; }
int vk_sync_fence_wait(uint64_t value, uint64_t timeout_ns) { (void)value, (void)timeout_ns; return 1; }
void vk_texture_lock(void) {}
void vk_texture_unlock(void) {}
void rec_drain(void) {}
void vk_exec_draw_new_cb(void) {}
void vk_exec_barrier(VkExec *ex) { barrier(ex->cb); }
const void *vk_usnap_bytes(uint64_t addr, uint64_t size) { (void)addr, (void)size; return NULL; }
PFN_vkCmdPushDescriptorSetKHR vk_pipeline_push_fn(void) {
    return (PFN_vkCmdPushDescriptorSetKHR)vkGetDeviceProcAddr(dev, "vkCmdPushDescriptorSetKHR");
}
void rec_push(PFN_vkCmdPushDescriptorSetKHR fn, VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipelineLayout layout, uint32_t set,
              uint32_t n, const VkWriteDescriptorSet *w) { fn(cb, bp, layout, set, n, w); }
// what a frame drops goes when it is done
static struct { VkImage image; VmaAllocation mem; VkImageView view; } later[64];
static int n_later;
void vk_defer_view(VkImageView view) { if (view) later[n_later++].view = view; }
void vk_defer_image(VkImage image, VmaAllocation mem) { if (image) later[n_later].image = image, later[n_later++].mem = mem; }
static VkImageView view_of(VkImage image, VkFormat format) {
    VkImageViewCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = image, .viewType = VK_IMAGE_VIEW_TYPE_2D,
                                .format = format, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    VkImageView v;
    CK(vkCreateImageView(dev, &vi, NULL, &v));
    return v;
}
VkImageView vk_exec_target_view(const VkTexImage *img, VkFormat format, VkImageViewType type, uint32_t aspect, uint32_t level,
                                uint32_t base, uint32_t layers, int blocks) {
    (void)type, (void)aspect, (void)level, (void)base, (void)layers, (void)blocks;
    VkImageView v = view_of(img->image, format);
    vk_defer_view(v);
    return v;
}

// ---- a frame
enum { SDR = VK_FORMAT_A2B10G10R10_UNORM_PACK32, HDR = VK_FORMAT_B10G11R11_UFLOAT_PACK32 };
typedef struct { uint32_t w, h; VkFormat format; Img src, depth, motion; VkImageView dv, mv; } Scene;
static VkCommandBuffer cb;
static VkExec ex;
static uint64_t now_frame = 1;

static Scene scene_new(uint32_t w, uint32_t h, VkFormat format) {
    Scene s = {.w = w, .h = h, .format = format, .src = make_img(format, w, h, 0), .depth = make_img(VK_FORMAT_R32_SFLOAT, w, h, 1),
               .motion = make_img(VK_FORMAT_R16G16_SFLOAT, w, h, 1)};
    s.dv = view_of(s.depth.img, VK_FORMAT_R32_SFLOAT), s.mv = view_of(s.motion.img, VK_FORMAT_R16G16_SFLOAT);
    return s;
}
static void scene_free(Scene *s) {
    vkDestroyImageView(dev, s->dv, NULL), vkDestroyImageView(dev, s->mv, NULL);
    free_img(&s->src), free_img(&s->depth), free_img(&s->motion);
}

static float tiny(uint32_t v, int mantissa) {   // an unsigned float with 5 bits of exponent
    const uint32_t e = v >> mantissa & 31, m = v & ((1u << mantissa) - 1);
    return e ? ldexpf(1 + (float)m / (float)(1u << mantissa), (int)e - 15) : ldexpf((float)m / (float)(1u << mantissa), -14);
}

// Records one frame of grey `value` (linear). Returns whether it was upscaled, and then what came out in the middle.
static int frame(const Scene *s, const Img *dst, float value, float *got) {
    vk_upscale_poll();
    const uint64_t f = __atomic_add_fetch(&gfx_counters.frames, 1, __ATOMIC_RELAXED);
    (void)f, now_frame++;
    float j[2];
    vk_upscale_jitter(now_frame, s->depth.img, s->w, s->h, j);
    VkCommandBufferBeginInfo bi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    CK(vkBeginCommandBuffer(cb, &bi));
    const VkImage im[4] = {s->src.img, s->depth.img, s->motion.img, dst->img};
    const VkClearColorValue c[4] = {{.float32 = {value, value, value, 1}}, {.float32 = {0.9f}}, {.float32 = {0}}, {.float32 = {0}}};
    const VkImageSubresourceRange rg = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    for (int i = 0; i < 4; i++) {
        VkImageMemoryBarrier2 b = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2, .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                                   .dstAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT, .newLayout = VK_IMAGE_LAYOUT_GENERAL, .image = im[i],
                                   .subresourceRange = rg};
        VkDependencyInfo d = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &b};
        vkCmdPipelineBarrier2(cb, &d);
        vkCmdClearColorImage(cb, im[i], VK_IMAGE_LAYOUT_GENERAL, &c[i], 1, &rg);
    }
    barrier(cb);
    ex.cb = cb, ex.fence = ++fence_now;
    const VkFrameInputs in = {.frame = now_frame, .depth = {s->depth.img, s->dv, VK_FORMAT_R32_SFLOAT, 0, s->w, s->h},
                              .motion = {s->motion.img, s->mv, VK_FORMAT_R16G16_SFLOAT, 0, s->w, s->h}, .jitter = {j[0], j[1]},
                              .near_z = 0.2f, .far_z = 2000, .fov_y = 1};
    const VkImageUsageFlags use = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    const VkTexImage src = {.image = s->src.img, .format = s->format, .usage = use, .type = VK_IMAGE_TYPE_2D, .width = s->w, .height = s->h, .samples = 1};
    const VkTexImage out = {.image = dst->img, .format = s->format, .usage = use, .type = VK_IMAGE_TYPE_2D, .width = dst->w, .height = dst->h, .samples = 1};
    const int done = vk_upscale_record(&ex, &in, s->depth.img, &src, &out);
    if (mid_frame) setting = mid_frame, settings++, mid_frame = NULL, vk_upscale_poll(), vk_upscale_poll();   // as each pass after it does
    barrier(cb);
    VkBufferImageCopy copy = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {dst->w, dst->h, 1}};
    vkCmdCopyImageToBuffer(cb, dst->img, VK_IMAGE_LAYOUT_GENERAL, dst->buf, 1, &copy);
    CK(vkEndCommandBuffer(cb));
    if (n_errors) printf("FAILED: validation errors, the frame is not submitted: it could reset the graphics driver\n"), exit(1);
    VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb};
    vk_queue_lock();   // AMD's files may be running their first frame on the thread that sets them up
    CK(vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE));
    CK(vkQueueWaitIdle(queue));
    vk_queue_unlock();
    fence_done = fence_now;
    for (int i = 0; i < n_later; i++) {
        if (later[i].view) vkDestroyImageView(dev, later[i].view, NULL);
        if (later[i].image) vmaDestroyImage(ctx.vma, later[i].image, later[i].mem);
    }
    memset(later, 0, sizeof later), n_later = 0;
    const uint32_t px = ((const uint32_t *)dst->map)[(size_t)(dst->h / 2) * dst->w + dst->w / 2];
    *got = s->format == SDR ? (float)(px & 1023) / 1023 : tiny(px & 2047, 6);
    return done;
}

// Frames until the upscaler `want` (gfx_upscaler_state) runs, then some more: each has to keep the colour.
static void run(const char *what, const Scene *s, const Img *dst, int want) {
    const float value = s->format == SDR ? 0.25f : 2.5f;
    float got = 0;
    int first = -1;
    vk_present_picture = (uint64_t)dst->w << 32 | dst->h;
    const uint64_t end = plat_now_ns() + 20000000000ull;
    for (int i = 0; first < 0 && plat_now_ns() < end; i++) {
        if (frame(s, dst, value, &got) && gfx_upscaler_state() == want) first = i;
        else if (want <= 0 && i > 20 && gfx_upscaler_state() == want) break;
        else Sleep(5);
    }
    if (want <= 0) {
        check(first < 0 && gfx_upscaler_state() == want, what);
        printf("  %s: nothing upscales, state %d\n", what, gfx_upscaler_state());
        return;
    }
    check(first >= 0, what);
    int kept = 0;
    for (int i = 0; i < 12; i++) kept += frame(s, dst, value, &got) && fabsf(got - value) < value * 0.03f && gfx_upscaler_state() == want;
    check(kept == 12, "a frame was left out, or its colour changed");
    printf("  %s: %ux%u -> %ux%u%s, %d of 12 frames right, %.3f from %.3f\n", what, s->w, s->h, dst->w, dst->h, s->format == HDR ? " HDR" : "", kept,
           got, value);
}

static void choose(const char *v) { setting = v, settings++; }

// The upscaler is switched off while the frame it is in is still being recorded: that frame has to come out right.
static void switch_mid_frame(const Scene *s, const Img *dst) {
    float got = 0;
    mid_frame = "fsr1";
    const int done = frame(s, dst, 0.25f, &got);
    check(done && fabsf(got - 0.25f) < 0.0075f, "the frame in which the upscaler was switched off is wrong");
    check(!frame(s, dst, 0.25f, &got), "it goes on after it was switched off within a frame");
    printf("  switched off within a frame: %d validation errors so far\n", n_errors);
}

int main(int argc, char **argv) {
    const char *mode = argc > 1 ? argv[1] : "";
    setvbuf(stdout, NULL, _IONBF, 0);
    if (!make_device()) return printf("SKIP: no discrete GPU\n"), 77;
    ctx = (VkCtx){.instance = inst, .phys = phys, .device = dev, .gfx_family = fam, .gfx_queue = queue};
    vkGetPhysicalDeviceProperties(phys, &ctx.props);
    VmaAllocatorCreateInfo vi = {.physicalDevice = phys, .device = dev, .instance = inst, .vulkanApiVersion = VK_API_VERSION_1_3};
    CK(vmaCreateAllocator(&vi, &ctx.vma));
    VkCommandPoolCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, .queueFamilyIndex = fam};
    VkCommandPool pool;
    CK(vkCreateCommandPool(dev, &pi, NULL, &pool));
    VkCommandBufferAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = pool, .commandBufferCount = 1};
    CK(vkAllocateCommandBuffers(dev, &ai, &cb));
    Scene game = scene_new(854, 480, SDR), half_ = scene_new(640, 360, SDR), full = scene_new(1280, 720, SDR), hdr = scene_new(854, 480, HDR);
    Img sdr_out = make_img(SDR, 1280, 720, 0), hdr_out = make_img(HDR, 1280, 720, 0);
    if (!strncmp(mode, "dlss", 4)) {
        const char *ext[16];
        if (vk_dlss_prepare()) vk_dlss_instance_exts(ext, 16);   // what vk_device.c does before the device
        choose("dlss");
        const int state = !strcmp(mode, "dlss") ? 5 : -1;
        run("DLSS", &game, &sdr_out, state);
        if (state > 0) {
            run("DLSS, a smaller 3D", &half_, &sdr_out, 5), run("DLSS as anti-aliasing", &full, &sdr_out, 5), run("DLSS in HDR", &hdr, &hdr_out, 5);
            HMODULE ngx = GetModuleHandleA(getenv("NGX_STAND_IN"));
            const int *errors = ngx ? (const int *)(void *)GetProcAddress(ngx, "stand_in_errors") : NULL;
            const int *runs = ngx ? (const int *)(void *)GetProcAddress(ngx, "stand_in_evaluations") : NULL;
            check(errors && !*errors, "the stand-in found errors in what it was given");
            check(runs && *runs >= 52, "the stand-in was not called for every frame");
            if (runs) printf("  the stand-in ran %d times and found %d errors\n", *runs, *errors);
        }
    } else if (!strcmp(mode, "dlls")) {
        choose("fsr4"), run("FSR 4", &game, &sdr_out, 4);
        choose("fsr3"), run("FSR 3", &game, &sdr_out, 3), run("FSR 3, a smaller 3D", &half_, &sdr_out, 3), run("FSR 3 in HDR", &hdr, &hdr_out, 3);
        run("FSR 3", &game, &sdr_out, 3), switch_mid_frame(&game, &sdr_out);
    } else {
        choose("fsr4"), run("FSR 4 chosen, without AMD's files", &game, &sdr_out, 3);
        choose("fsr3"), run("FSR 3", &game, &sdr_out, 3), run("FSR 3, a smaller 3D", &half_, &sdr_out, 3);
        run("FSR 3 as anti-aliasing", &full, &sdr_out, 3), run("FSR 3 in HDR", &hdr, &hdr_out, 3);
        run("FSR 3", &game, &sdr_out, 3), switch_mid_frame(&game, &sdr_out);
        choose("fsr3"), run("FSR 3 chosen again", &game, &sdr_out, 3);
        if (!strcmp(mode, "late")) {   // the menu has fetched AMD's files: FSR 3 goes on until they are ready
            CreateDirectoryA("fsr", NULL);
            for (int i = 0; i < 2; i++) {
                const char *const name[] = {"amd_fidelityfx_loader_vk.dll", "amd_fidelityfx_upscaler_vk.dll"};
                char from[1024], to[1024];
                snprintf(from, sizeof from, "%s/%s", argv[2], name[i]), snprintf(to, sizeof to, "fsr/%s", name[i]);
                check(CopyFileA(from, to, FALSE), "AMD's file could not be copied");
            }
            downloads++;
            float got;
            int gaps = 0;
            for (int i = 0; i < 400; i++) gaps += !frame(&game, &sdr_out, 0.25f, &got), Sleep(5);
            check(gaps < 30, "FSR 3 did not go on while AMD's files were being set up");   // the change of the picture's format aside
            choose("fsr4"), run("AMD's files after a download", &game, &sdr_out, 4);
        }
    }
    choose("fsr1"), frame(&game, &sdr_out, 0.25f, &(float){0});
    check(!wanted && !frame(&game, &sdr_out, 0.25f, &(float){0}), "it goes on after FSR 1 was chosen");
    vkDeviceWaitIdle(dev);
    vk_upscale_release(), vk_dlss_release();
    scene_free(&game), scene_free(&half_), scene_free(&full), scene_free(&hdr), free_img(&sdr_out), free_img(&hdr_out);
    vkDestroyCommandPool(dev, pool, NULL);
    vmaDestroyAllocator(ctx.vma);
    printf("validation: %d errors, and %d about AMD's own shaders\n", n_errors, n_shader_errors);
    check(!n_errors, "validation errors");
    n_errors = 1000;   // the layer now lists what the FSR 4 context still has: not printed
    vkDestroyDevice(dev, NULL);
    if (failures) printf("FAILED: %d\n", failures);
    else printf("ok\n");
    return failures != 0;
}
