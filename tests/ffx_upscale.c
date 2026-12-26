// The FSR upscaling (runtime/vk_ffx_upscale.c) with AMD's DLLs, on a device of its own and without game files: a scene
// with more detail than the render size can hold is sampled on the CPU as the game's frames are, moved by the jitter, and
// the result is compared with the same scene at the output's size. It has to come closer to that than a plain stretch of
// one frame does, standing still and with a moving camera. Built and run by ffx_upscale_test.py.
//
//   ffx_upscale [--size W H] [--render W H] [--only 3|4] [--hdr] [--no-validation] [--spoil jitter|motion|none]
//               [--time] [--where] [--expect-none]
//
// --spoil gives a wrong input on purpose: the jitter or the motion with the wrong sign, or no jitter at all. --where looks
// for an offset of the result and writes it to still.pgm and moving.pgm.
#define VK_REC_IMPL   // the plain vkCmd* calls: there is no recorder thread here (vk_rec.h)
unsigned vendor_files_generation(void) { return 0; }   // the menu downloads nothing here
#include "vk_ffx_upscale.c"
#include "vk_ffx_api.c"
#include "ffx_device.h"

static uint32_t W = 1280, H = 720, RW, RH;
static int hdr, shifts;

// The camera is at (pan, 0, 0) and looks along -z: a wall at z = -40 with a board at -15 before it.
#define Z_NEAR 0.2
#define Z_FAR 2000.0
#define FOV_Y 1.0472

static double hash(int x, int y) {
    uint32_t h = (uint32_t)x * 374761393u + (uint32_t)y * 668265263u;
    h = (h ^ h >> 13) * 1274126177u;
    return ((h ^ h >> 16) & 0xffff) / 65535.0;
}

static double smooth(double x, double y) {
    double fx = floor(x), fy = floor(y), a = x - fx, b = y - fy;
    int ix = (int)fx, iy = (int)fy;
    a = a * a * (3 - 2 * a), b = b * b * (3 - 2 * b);
    return (hash(ix, iy) * (1 - a) + hash(ix + 1, iy) * a) * (1 - b) + (hash(ix, iy + 1) * (1 - a) + hash(ix + 1, iy + 1) * a) * b;
}

// The sRGB-encoded grey at px, py of a w x h picture, and its distance. The wall has a grain of 5 output pixels and slanted
// stripes with hard edges every 14, the board stripes of 3: their edges are finer than the render size shows in one frame.
static double scene(double pan, double px, double py, double w, double h, double *z) {
    double f = h / 2 / tan(FOV_Y / 2), dx = (px - w / 2) / f, dy = -(py - h / 2) / f, of = H / 2.0 / tan(FOV_Y / 2);
    double x = pan + dx * 15, y = dy * 15, u;
    if (fabs(x) < 4 && fabs(y) < 4) {
        *z = 15;
        u = (x + 0.3 * y) * of / 15 / 6;
        return u - floor(u) < 0.5 ? 0.7 : 0.3;
    }
    *z = 40;
    x = (pan + dx * 40) * of / 40, y = dy * of;
    u = (x * 0.8 + y * 0.6) / 28;
    return 0.2 + 0.3 * smooth(x / 5, y / 5) + (u - floor(u) < 0.5 ? 0.3 : 0);
}
static double decode(double v) { return v <= 0.04045 ? v / 12.92 : pow((v + 0.055) / 1.055, 2.4); }
static double encode(double v) { return v <= 0 ? 0 : v <= 0.0031308 ? v * 12.92 : 1.055 * pow(v, 1 / 2.4) - 0.055; }

enum { COLOR, DEPTH, MOTION, RESULT, IMAGES };
typedef struct { double pan, dpan, jx, jy; Img *im; uint32_t band, n; } Job;
static DWORD WINAPI draw_band(void *p) {
    const Job *j = p;
    Img *im = j->im;
    double f = RH / 2.0 / tan(FOV_Y / 2), z, sign = !strcmp(spoil, "motion") ? -1 : 1;
    for (uint32_t y = RH * j->band / j->n; y < RH * (j->band + 1) / j->n; y++) for (uint32_t x = 0; x < RW; x++) {
        double v = scene(j->pan, x + 0.5 - j->jx, y + 0.5 - j->jy, RW, RH, &z);
        uint16_t *c = (uint16_t *)im[COLOR].map + ((size_t)y * im[COLOR].w + x) * 4;
        c[0] = c[1] = c[2] = half((float)(hdr ? decode(v) * 2 : v)), c[3] = half(1);
        ((float *)im[DEPTH].map)[y * RW + x] = (float)(Z_FAR / (Z_FAR - Z_NEAR) - Z_FAR * Z_NEAR / ((Z_FAR - Z_NEAR) * z));
        uint16_t *m = (uint16_t *)im[MOTION].map + (y * RW + x) * 2;
        m[0] = half((float)(sign * j->dpan * f / z)), m[1] = 0;   // the camera moved right: the pixel was further right
        if (sign * j->dpan < 0) m[0] = half((float)(-sign * j->dpan * f / z)) | 0x8000;
    }
    return 0;
}

static VkCommandBuffer cb;
static VkQueryPool stamps;
static double gpu_ms, cpu_ms;

static float halton(uint32_t i, uint32_t b) {
    float f = 1, r = 0;
    for (; i; i /= b) f /= (float)b, r += f * (float)(i % b);
    return r;
}

static void frame(double pan, double dpan, uint32_t n, Img *im, int reset, int drawn) {
    double r = (double)W / RW;
    uint32_t i = n % (uint32_t)ceil(8 * r * r) + 1;
    double jx = halton(i, 2) - 0.5, jy = halton(i, 3) - 0.5;
    if (!strcmp(spoil, "none")) jx = jy = 0;
    if (!drawn) {
        Job b[16];
        HANDLE h[16];
        for (uint32_t k = 0; k < 16; k++) b[k] = (Job){pan, dpan, jx, jy, im, k, 16}, h[k] = CreateThread(NULL, 0, draw_band, &b[k], 0, NULL);
        WaitForMultipleObjects(16, h, TRUE, INFINITE);
        for (int k = 0; k < 16; k++) CloseHandle(h[k]);
    }
    VkCommandBufferBeginInfo bi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    CK(vkBeginCommandBuffer(cb, &bi));
    vkCmdResetQueryPool(cb, stamps, 0, 2);
    for (int k = 0; k < IMAGES && !drawn; k++) {
        VkImageMemoryBarrier2 b = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2, .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                                   .dstAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT, .newLayout = VK_IMAGE_LAYOUT_GENERAL, .image = im[k].img,
                                   .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
        VkDependencyInfo d = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &b};
        vkCmdPipelineBarrier2(cb, &d);
        VkBufferImageCopy c = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {im[k].w, im[k].h, 1}};
        if (k != RESULT) vkCmdCopyBufferToImage(cb, im[k].buf, im[k].img, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
    }
    barrier(cb);
    double s = !strcmp(spoil, "jitter") ? -1 : 1;
    VkFrameInputs in = {.depth = {.image = im[DEPTH].img, .format = VK_FORMAT_R32_SFLOAT, .w = RW, .h = RH},
                        .motion = {.image = im[MOTION].img, .format = VK_FORMAT_R16G16_SFLOAT, .w = RW, .h = RH},
                        .jitter = {(float)(s * jx), (float)(s * jy)}, .near_z = Z_NEAR, .far_z = Z_FAR, .fov_y = (float)FOV_Y};
    VkInputImage col = {.image = im[COLOR].img, .w = im[COLOR].w, .h = im[COLOR].h}, out = {.image = im[RESULT].img, .w = W, .h = H};
    vkCmdWriteTimestamp2(cb, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, stamps, 0);
    uint64_t t0 = plat_now_ns();
    if (!vk_ffx_upscale_record(cb, &in, &col, &out, 16.6f, reset)) printf("FAIL: not recorded\n"), exit(1);
    cpu_ms = (double)(plat_now_ns() - t0) / 1e6;
    barrier(cb);
    vkCmdWriteTimestamp2(cb, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, stamps, 1);
    VkBufferImageCopy c = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {W, H, 1}};
    if (!drawn) vkCmdCopyImageToBuffer(cb, im[RESULT].img, VK_IMAGE_LAYOUT_GENERAL, im[RESULT].buf, 1, &c);
    CK(vkEndCommandBuffer(cb));
    VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb};
    CK(vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE));
    CK(vkQueueWaitIdle(queue));
    uint64_t ts[2];
    CK(vkGetQueryPoolResults(dev, stamps, 0, 2, sizeof ts, ts, 8, VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT));
    gpu_ms = (double)(ts[1] - ts[0]) * ts_period / 1e6;
}

static float unhalf(uint16_t v) {
    int e = v >> 10 & 31;
    float m = (float)(v & 0x3ff) / 1024.0f, r = e ? ldexpf(1 + m, e - 15) : ldexpf(m, -14);
    return v & 0x8000 ? -r : r;
}

// The mean differences, of 255 and in sRGB-encoded values, to the scene at the output's size: of the result, and of a
// bilinear stretch of one frame without jitter.
static void judge(const char *what, double pan, const Img *im, double *fsr, double *plain) {
    const uint16_t *o = (const uint16_t *)im[RESULT].map;
    double a = 0, b = 0, z;
    long n = 0;
    for (uint32_t y = H / 8; y < H * 7 / 8; y += 2) for (uint32_t x = W / 8; x < W * 7 / 8; x += 3) {
        double want = 0;
        for (int k = 0; k < 64; k++) want += decode(scene(pan, x + (k % 8 + 0.5) / 8, y + (k / 8 + 0.5) / 8, W, H, &z)) / 64;
        want = encode(want);
        double got = unhalf(o[((size_t)y * W + x) * 4]);
        if (hdr) got = encode(got / 2);
        double sx = (x + 0.5) * RW / W - 0.5, sy = (y + 0.5) * RH / H - 0.5, fx = sx - floor(sx), fy = sy - floor(sy), st = 0;
        for (int k = 0; k < 4; k++)
            st += (k & 1 ? fx : 1 - fx) * (k >> 1 ? fy : 1 - fy) * scene(pan, floor(sx) + (k & 1) + 0.5, floor(sy) + (k >> 1) + 0.5, RW, RH, &z);
        a += fabs(got - want), b += fabs(st - want), n++;
    }
    *fsr = a / n * 255, *plain = b / n * 255;
    if (shifts) {   // where the result sits: its difference to the scene moved by a fraction of an output pixel
        double best = 1e9, bx = 0, by = 0;
        for (int dy = -8; dy <= 8; dy += 2) for (int dx = -8; dx <= 8; dx += 2) {
            double e = 0;
            long m = 0;
            for (uint32_t y = H / 8; y < H * 7 / 8; y += 5) for (uint32_t x = W / 8; x < W * 7 / 8; x += 7) {
                double want = 0;
                for (int k = 0; k < 16; k++) want += decode(scene(pan, x + dx / 8.0 + (k % 4 + 0.5) / 4, y + dy / 8.0 + (k / 4 + 0.5) / 4, W, H, &z)) / 16;
                double got = unhalf(o[((size_t)y * W + x) * 4]);
                e += fabs((hdr ? encode(got / 2) : got) - encode(want)), m++;
            }
            if (e / m < best) best = e / m, bx = dx / 8.0, by = dy / 8.0;
        }
        printf("    closest when the scene is moved by %.2f %.2f output pixels: %.2f\n", bx, by, best * 255);
        FILE *f = fopen(what[0] == 's' ? "still.pgm" : "moving.pgm", "wb");
        fprintf(f, "P5 %u %u 255\n", W, H);
        for (size_t i = 0; i < (size_t)W * H; i++) {
            double got = unhalf(o[i * 4]);
            fputc((int)(fmin(fmax(hdr ? encode(got / 2) : got, 0), 1) * 255 + 0.5), f);
        }
        fclose(f);
    }
    printf("  %-22s error %.2f of 255, a plain stretch %.2f\n", what, *fsr, *plain);
}

static int open_wait(VkCtx *c, int v) {
    int never = 0, got = 0;
    for (int i = 0; i < 6000 && !got && !never; i++)
        if (!(got = vk_ffx_upscale_open(c, v, RW, RH, W, H, hdr, &never))) Sleep(10);
    return got;
}

int main(int argc, char **argv) {
    int only = 0, timing = 0, none = 0, never = 0;
    setvbuf(stdout, NULL, _IONBF, 0);
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--no-validation")) no_validation = 1;
        else if (!strcmp(argv[i], "--size") && i + 2 < argc) W = (uint32_t)atoi(argv[i + 1]), H = (uint32_t)atoi(argv[i + 2]), i += 2;
        else if (!strcmp(argv[i], "--render") && i + 2 < argc) RW = (uint32_t)atoi(argv[i + 1]), RH = (uint32_t)atoi(argv[i + 2]), i += 2;
        else if (!strcmp(argv[i], "--only") && i + 1 < argc) only = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--spoil") && i + 1 < argc) spoil = argv[++i];
        else if (!strcmp(argv[i], "--hdr")) hdr = 1;
        else if (!strcmp(argv[i], "--time")) timing = 1;
        else if (!strcmp(argv[i], "--where")) shifts = 1;
        else if (!strcmp(argv[i], "--expect-none")) none = 1;
        else return printf("unknown option %s\n", argv[i]), 2;
    }
    if (!RW) RW = (W * 2 + 2) / 3, RH = (H * 2 + 2) / 3;
    if (!make_device()) return printf("SKIP: no discrete GPU\n"), 77;
    VkCtx c = {.instance = inst, .phys = phys, .device = dev, .gfx_family = fam, .gfx_queue = queue};
    if (none) {
        check(!open_wait(&c, 4) && !vk_ffx_upscale_open(&c, 4, RW, RH, W, H, hdr, &never) && never, "a version was offered without the DLLs");
        vk_ffx_upscale_release(&c);
        vkDestroyDevice(dev, NULL);
        return failures ? 1 : (printf("ok: nothing offered\n"), 0);
    }
    VkCommandPoolCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, .queueFamilyIndex = fam};
    VkCommandPool pool;
    CK(vkCreateCommandPool(dev, &pi, NULL, &pool));
    VkCommandBufferAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = pool, .commandBufferCount = 1};
    CK(vkAllocateCommandBuffers(dev, &ai, &cb));
    VkQueryPoolCreateInfo qi = {.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = 2};
    CK(vkCreateQueryPool(dev, &qi, NULL, &stamps));
    Img im[IMAGES];
    im[COLOR] = make_img(VK_FORMAT_R16G16B16A16_SFLOAT, W, H, 1);   // as large as the output: only its corner is used
    im[RESULT] = make_img(VK_FORMAT_R16G16B16A16_SFLOAT, W, H, 1);
    im[DEPTH] = make_img(VK_FORMAT_R32_SFLOAT, RW, RH, 1);
    im[MOTION] = make_img(VK_FORMAT_R16G16_SFLOAT, RW, RH, 1);
    for (int v = 4; v >= 3; v--) {
        if (only && v != only) continue;
        vk_ffx_upscale_close(&c);
        double before = used_mb(), fsr, plain, pan = 0;
        int got = open_wait(&c, v);
        if (!got) { check(0, "no version came up"); break; }
        if (got != v) { printf("FSR %d is not available here\n", v); continue; }
        printf("== FSR %s, %ux%u -> %ux%u%s, %.0f MB of graphics memory\n", U.name[v], RW, RH, W, H, hdr ? " HDR" : "", used_mb() - before);
        uint32_t n = 0;
        for (; n < 48; n++) {
            frame(0, 0, n, im, n == 0, 0);
            if (n) continue;
            printf("  the first frame took %.1f ms to record\n", cpu_ms);
            check(cpu_ms < 100, "the first frame holds up the thread that draws");
        }
        judge("still, 48 frames:", 0, im, &fsr, &plain);
        check(fsr < plain, "a still scene is no better than a plain stretch");
        for (; n < 96; n++) pan += 0.013, frame(pan, 0.013, n, im, 0, 0);
        judge("a moving camera:", pan, im, &fsr, &plain);
        check(fsr < plain * 1.5, "a moving scene is much worse than a plain stretch");
        if (timing) {
            double g = 0, r = 0;
            for (int i = 0; i < 200; i++) {
                frame(pan, 0, n, im, 0, 1);
                if (i >= 20) g += gpu_ms, r += cpu_ms;
            }
            printf("  GPU %.3f ms, recording %.3f ms a frame (mean of 180)\n", g / 180, r / 180);
        }
    }
    vkDeviceWaitIdle(dev);
    for (int i = 0; i < 4 && !only; i++) {   // off and on again, as the setting does while the game runs
        vk_ffx_upscale_close(&c);
        check(!U.v3.ctx, "FSR 3 kept its context");
        check(open_wait(&c, 3 + (i & 1)) >= 3, "it did not come back");
    }
    vk_ffx_upscale_release(&c);
    for (int i = 0; i < IMAGES; i++) free_img(&im[i]);
    vkDestroyQueryPool(dev, stamps, NULL), vkDestroyCommandPool(dev, pool, NULL);
    printf("validation: %d errors, and %d about AMD's own shaders\n", n_errors, n_shader_errors);
    check(!n_errors, "validation errors");
    n_errors = 1000;   // the layer now lists what the FSR 4 context still has: not printed
    vkDestroyDevice(dev, NULL);
    if (failures) printf("FAILED: %d\n", failures);
    else printf("ok\n");
    return failures != 0;
}
