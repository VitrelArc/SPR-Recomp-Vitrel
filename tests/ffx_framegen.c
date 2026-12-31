// The FSR frame generation (runtime/vk_ffx.c) with AMD's DLLs, on a device of its own and without game files: a scene
// drawn on the CPU goes in as the game's frames would, and the made frame is compared with the same scene drawn at every
// time between the two frames. It has to be closest to the one half way. Built and run by ffx_framegen_test.py, which
// puts AMD's DLLs into the folder "fsr" next to it.
//
//   ffx_framegen [--size W H] [--render W H] [--only 3|4] [--no-validation] [--spoil sign|motion|depth|camera]
//                [--time] [--hdr] [--destroy4] [--expect-none]
//
// --spoil gives a wrong input on purpose, to see what it does. --time: 200 more frames, for the GPU time without
// validation. --hdr: the picture as the game's own HDR mode gives it, PQ in RGB10A2. --destroy4 destroys the FSR 4 context, which vk_ffx.c never does: it can crash with 0xC0000374 (see there).
// --expect-none: no DLLs next to the program, nothing may be offered.
#define VK_REC_IMPL   // the plain vkCmd* calls: there is no recorder thread here (vk_rec.h)
unsigned vendor_files_generation(void) { return 0; }   // the menu downloads nothing here
#include "vk_ffx.c"
#include "vk_ffx_api.c"

#include "ffx_device.h"

static uint32_t W = 2560, H = 1440;

// ---- The scene. The camera is at (CAM_DX t, 0, 0) and looks along -z, up is +y: a textured wall at z = -40, a still box
// at -15 and a box at -20 that also moves up by itself (its motion vectors are the camera's only, as the game's are). The
// HUD stands still over it.
#define Z_NEAR 0.2
#define Z_FAR 2000.0
#define FOV_Y 1.0472
#define CAM_DX 0.4
#define OWN_DY 0.16

static double hash(int x, int y, int s) {
    uint32_t h = (uint32_t)x * 374761393u + (uint32_t)y * 668265263u + (uint32_t)s * 2246822519u;
    h = (h ^ h >> 13) * 1274126177u;
    return ((h ^ h >> 16) & 0xffff) / 65535.0;
}
static double noise(double x, double y, int s) {
    double fx = floor(x), fy = floor(y), a = x - fx, b = y - fy;
    int ix = (int)fx, iy = (int)fy;
    a = a * a * (3 - 2 * a), b = b * b * (3 - 2 * b);
    return (hash(ix, iy, s) * (1 - a) + hash(ix + 1, iy, s) * a) * (1 - b) + (hash(ix, iy + 1, s) * (1 - a) + hash(ix + 1, iy + 1, s) * a) * b;
}

enum { WALL, BOX, MOVER };
// What the pixel at px, py of a w x h picture shows at time t: its colour (rgb may be NULL), its distance *z.
static int scene(double t, double px, double py, uint32_t w, uint32_t h, double rgb[3], double *z) {
    double f = h / 2.0 / tan(FOV_Y / 2), dx = (px - w / 2.0) / f, dy = -(py - h / 2.0) / f, cx = CAM_DX * t;
    double x = cx + dx * 15, y = dy * 15;
    int id = WALL;
    *z = 40;
    if (fabs(x - 5) < 2.5 && fabs(y) < 2.5) id = BOX, *z = 15;
    else {
        x = cx + dx * 20, y = dy * 20 - OWN_DY * t;
        if (fabs(x + 5) < 3 && fabs(y) < 3) id = MOVER, *z = 20;
        else x = cx + dx * 40, y = dy * 40;
    }
    double s = 40 / *z;   // the texture's grain has the same size on the screen everywhere
    for (int c = 0; rgb && c < 3; c++)
        rgb[c] = 0.1 + 0.55 * noise(x * s * 0.9 + 100 * id, y * s * 0.9, c) + 0.25 * noise(x * s * 2.7, y * s * 2.7 + 50 * id, c + 7) +
                 (id == BOX && c == 0 ? 0.1 : 0);
    return id;
}
static int hud(uint32_t x, uint32_t y, double rgb[3]) {
    if (x < W / 16 || x >= W * 5 / 16 || y < H / 16 || y >= H * 3 / 16) return 0;
    double v = x / 6 % 3 == 0 ? 0.95 : 0.05;
    if (rgb) rgb[0] = v, rgb[1] = v, rgb[2] = v * 0.5;
    return 1;
}
static uint8_t u8(double v) { return (uint8_t)(v < 0 ? 0 : v > 1 ? 255 : v * 255 + 0.5); }
enum { COLOR, HUDLESS, DEPTH, MOTION, MADE, IMAGES };
typedef struct { double t; Img *im; uint32_t band, n; } Job;
static DWORD WINAPI draw_band(void *p) {
    const Job *j = p;
    Img *im = j->im;
    double rgb[3], z;
    for (uint32_t y = H * j->band / j->n; y < H * (j->band + 1) / j->n; y++) for (uint32_t x = 0; x < W; x++) {
        scene(j->t, x + 0.5, y + 0.5, W, H, rgb, &z);
        for (int k = HUDLESS; k >= COLOR; k--) {
            uint8_t *o = im[k].map + (y * W + x) * 4;
            if (k == COLOR) hud(x, y, rgb);
            o[0] = u8(rgb[0]), o[1] = u8(rgb[1]), o[2] = u8(rgb[2]), o[3] = 255;
        }
    }
    const uint32_t rw = im[DEPTH].w, rh = im[DEPTH].h;
    const double f = rh / 2.0 / tan(FOV_Y / 2), sign = !strcmp(spoil, "sign") ? -1 : !strcmp(spoil, "motion") ? 0 : 1;
    for (uint32_t y = rh * j->band / j->n; y < rh * (j->band + 1) / j->n; y++) for (uint32_t x = 0; x < rw; x++) {
        scene(j->t, x + 0.5, y + 0.5, rw, rh, NULL, &z);
        ((float *)im[DEPTH].map)[y * rw + x] =
            !strcmp(spoil, "depth") ? 1 : (float)(Z_FAR / (Z_FAR - Z_NEAR) - Z_FAR * Z_NEAR / ((Z_FAR - Z_NEAR) * z));
        // the camera moved right by CAM_DX, so a frame ago the pixel was further right
        uint16_t *m = (uint16_t *)im[MOTION].map + (y * rw + x) * 2;
        m[0] = half((float)(sign * CAM_DX * f / z)), m[1] = 0;
    }
    return 0;
}
static void draw(double t, Img *im) {
    Job b[16];
    HANDLE h[16];
    for (uint32_t i = 0; i < 16; i++) b[i] = (Job){t, im, i, 16}, h[i] = CreateThread(NULL, 0, draw_band, &b[i], 0, NULL);
    WaitForMultipleObjects(16, h, TRUE, INFINITE);
    for (int i = 0; i < 16; i++) CloseHandle(h[i]);
}

// ---- Judging the made frame
// Its mean difference, of 255, to the scene at time t over the inner pixels of one kind.
static double diff(const uint8_t *img, double t, int kind) {
    double sum = 0, rgb[3], z;
    long n = 0;
    const uint32_t mx = W / 40, my = H / 36;   // this far from the kind's edges: what the frames uncover is not judged
    for (uint32_t y = my; y < H - my; y += 3) for (uint32_t x = W / 16; x < W - W / 16; x += 3) {
        double px = x + .5, py = y + .5;
        if (hud(x, y, NULL) || scene(t, px, py, W, H, rgb, &z) != kind || scene(t, px + mx, py, W, H, NULL, &z) != kind ||
            scene(t, px - mx, py, W, H, NULL, &z) != kind || scene(t, px, py + my, W, H, NULL, &z) != kind ||
            scene(t, px, py - my, W, H, NULL, &z) != kind) continue;
        for (int c = 0; c < 3; c++) sum += fabs(img[(y * W + x) * 4 + c] - rgb[c] * 255);
        n += 3;
    }
    return n ? sum / n : 1e9;
}
// made should be the scene at t - 0.5.
static void judge(const uint8_t *map, double t, int v, int hudless) {
    static const char *const name[] = {"wall", "still box", "moving box"};
    uint8_t *made = malloc((size_t)W * H * 4);
    memcpy(made, map, (size_t)W * H * 4);
    for (int k = 0; k < 3; k++) {
        double e[21];
        int best = 0;
        for (int i = 0; i <= 20; i++) if ((e[i] = diff(made, t - 1 + i * 0.05, k)) < e[best]) best = i;
        printf("  %-10s closest to t = %.2f (error %.2f of 255); at the last frame %.2f, half way %.2f, this frame %.2f\n",
               name[k], best * 0.05, e[best], e[0], e[10], e[20]);
        // what moves by itself has the wrong motion vector: the optical flow finds it, less exactly
        if (k == MOVER) check(best >= 6 && best <= 14 && e[10] < e[0] / 2 && e[10] < e[20] / 2, "the moving box is not half way");
        else check(best >= 9 && best <= 11 && e[10] < 2, "not half way");
    }
    double sum = 0, rgb[3];
    long n = 0;
    for (uint32_t y = H / 16 + 4; y < H * 3 / 16 - 4; y++) for (uint32_t x = W / 16 + 4; x < W * 5 / 16 - 4; x++) {
        hud(x, y, rgb);
        for (int c = 0; c < 3; c++) sum += fabs(made[(y * W + x) * 4 + c] - rgb[c] * 255), n++;
    }
    printf("  HUD error %.2f of 255\n", sum / n);
    check(sum / n < 2 || (v == 3 && !hudless), "the HUD moved");
    free(made);
}

static VkCommandBuffer cb;
static VkQueryPool stamps;
static double gpu_ms, cpu_ms;   // of the last frame

// With --hdr the drawn picture is taken as PQ code values in RGB10A2, white at 0.75 (about 1000 nits): there, and back.
static VkFormat fmt = VK_FORMAT_R8G8B8A8_UNORM;
static void repack(uint8_t *map, int to_hdr) {
    if (fmt == VK_FORMAT_R8G8B8A8_UNORM) return;
    uint32_t *p = (uint32_t *)map;
    for (size_t i = 0; i < (size_t)W * H; i++) {
        uint32_t v = p[i], o = to_hdr ? 3u << 30 : 0xffu << 24;
        for (int c = 0; c < 3; c++)
            if (to_hdr) o |= (uint32_t)((v >> (8 * c) & 255) / 255.0 * 0.75 * 1023 + 0.5) << (10 * c);
            else o |= (uint32_t)(fmin((v >> (10 * c) & 1023) / 1023.0 / 0.75, 1) * 255 + 0.5) << (8 * c);
        p[i] = o;
    }
}

// One frame at time t. drawn 1: the images hold it already.
static void frame(double t, Img *im, int hudless, int reset, int drawn) {
    if (!drawn) draw(t, im), repack(im[COLOR].map, 1), repack(im[HUDLESS].map, 1);
    VkCommandBufferBeginInfo bi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    CK(vkBeginCommandBuffer(cb, &bi));
    vkCmdResetQueryPool(cb, stamps, 0, 2);
    for (int i = 0; i < IMAGES && !drawn; i++) {   // the old contents are not needed
        VkImageMemoryBarrier2 b = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2, .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                                   .dstAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT, .newLayout = VK_IMAGE_LAYOUT_GENERAL, .image = im[i].img,
                                   .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
        VkDependencyInfo d = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &b};
        vkCmdPipelineBarrier2(cb, &d);
        VkBufferImageCopy c = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {im[i].w, im[i].h, 1}};
        if (i != MADE) vkCmdCopyBufferToImage(cb, im[i].buf, im[i].img, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
    }
    barrier(cb);
    VkFrameInputs in = {.depth = {.image = im[DEPTH].img, .format = VK_FORMAT_R32_SFLOAT, .w = im[DEPTH].w, .h = im[DEPTH].h},
                        .motion = {.image = im[MOTION].img, .format = VK_FORMAT_R16G16_SFLOAT, .w = im[MOTION].w, .h = im[MOTION].h},
                        .pos = {(float)(CAM_DX * t * (!strcmp(spoil, "camera") ? -1 : 1)), 0, 0},
                        .right = {1, 0, 0}, .up = {0, 1, 0}, .forward = {0, 0, -1}, .near_z = Z_NEAR, .far_z = Z_FAR, .fov_y = (float)FOV_Y};
    if (hudless) in.hudless = (VkInputImage){.image = im[HUDLESS].img, .format = fmt, .w = W, .h = H};
    vkCmdWriteTimestamp2(cb, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, stamps, 0);
    uint64_t t0 = plat_now_ns();
    if (!vk_ffx_record(cb, &in, im[COLOR].img, im[MADE].img, 16.6f, reset)) printf("FAIL: not recorded\n"), exit(1);
    cpu_ms = (double)(plat_now_ns() - t0) / 1e6;
    barrier(cb);
    vkCmdWriteTimestamp2(cb, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, stamps, 1);
    VkBufferImageCopy c = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {W, H, 1}};
    if (!drawn) vkCmdCopyImageToBuffer(cb, im[MADE].img, VK_IMAGE_LAYOUT_GENERAL, im[MADE].buf, 1, &c);
    CK(vkEndCommandBuffer(cb));
    VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb};
    CK(vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE));
    CK(vkQueueWaitIdle(queue));
    if (!drawn) repack(im[MADE].map, 0);
    uint64_t ts[2];
    CK(vkGetQueryPoolResults(dev, stamps, 0, 2, sizeof ts, ts, 8, VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT));
    gpu_ms = (double)(ts[1] - ts[0]) * ts_period / 1e6;
}

// Asks as the game's frames do until the set-up thread is done; returns the version that came, 0 for none.
static int open_wait(VkCtx *c, int v, uint32_t rw, uint32_t rh) {
    int never = 0, got = 0;
    for (int i = 0; i < 6000 && !got && !never; i++)
        if (!(got = vk_ffx_open(c, v, W, H, fmt, rw, rh, &never))) Sleep(10);
    return got;
}

int main(int argc, char **argv) {
    uint32_t rw = 0, rh = 0;
    int only = 0, timing = 0, destroy4 = 0, none = 0, never = 0;
    setvbuf(stdout, NULL, _IONBF, 0);
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--no-validation")) no_validation = 1;
        else if (!strcmp(argv[i], "--size") && i + 2 < argc) W = (uint32_t)atoi(argv[i + 1]), H = (uint32_t)atoi(argv[i + 2]), i += 2;
        else if (!strcmp(argv[i], "--render") && i + 2 < argc) rw = (uint32_t)atoi(argv[i + 1]), rh = (uint32_t)atoi(argv[i + 2]), i += 2;
        else if (!strcmp(argv[i], "--only") && i + 1 < argc) only = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--spoil") && i + 1 < argc) spoil = argv[++i];
        else if (!strcmp(argv[i], "--time")) timing = 1;
        else if (!strcmp(argv[i], "--hdr")) fmt = VK_FORMAT_A2B10G10R10_UNORM_PACK32;
        else if (!strcmp(argv[i], "--destroy4")) destroy4 = 1;
        else if (!strcmp(argv[i], "--expect-none")) none = 1;
        else return printf("unknown option %s\n", argv[i]), 2;
    }
    if (!rw) rw = W, rh = H;
    if (!make_device()) return printf("SKIP: no discrete GPU\n"), 77;
    VkCtx c = {.instance = inst, .phys = phys, .device = dev, .gfx_family = fam, .gfx_queue = queue};
    if (none) {
        check(!open_wait(&c, 4, 0, 0) && !vk_ffx_open(&c, 4, W, H, fmt, 0, 0, &never) && never, "a version was offered without the DLLs");
        vk_ffx_release(&c);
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
    Img im[IMAGES], small[IMAGES];
    im[COLOR] = make_img(fmt, W, H, 0);
    im[HUDLESS] = make_img(fmt, W, H, 0);
    im[MADE] = make_img(fmt, W, H, 1);
    im[DEPTH] = make_img(VK_FORMAT_R32_SFLOAT, rw, rh, 1);
    im[MOTION] = make_img(VK_FORMAT_R16G16_SFLOAT, rw, rh, 1);
    // the scene at another render size, as while the game loads one
    memcpy(small, im, sizeof im);
    small[DEPTH] = make_img(VK_FORMAT_R32_SFLOAT, 1024, 576, 1);
    small[MOTION] = make_img(VK_FORMAT_R16G16_SFLOAT, 1024, 576, 1);

    for (int v = 4; v >= 3; v--) {
        if (only && v != only) continue;
        vk_ffx_close(&c);
        double before = used_mb();
        int got = open_wait(&c, v, rw, rh);
        if (!got) { check(0, "no version came up"); break; }
        if (got != v) { printf("FSR %d is not available here\n", v); continue; }
        printf("FSR %s takes %.0f MB of graphics memory\n", F.name[v], used_mb() - before);
        for (int hudless = 1; hudless >= 0; hudless--) {
            double t = 0;
            printf("== FSR %s, picture %ux%u, scene %ux%u, %s\n", F.name[v], W, H, rw, rh, hudless ? "with the picture without the HUD" : "no picture without the HUD");
            frame(t, im, hudless, 1, 0);
            printf(" the second frame:\n"), frame(++t, im, hudless, 0, 0), judge(im[MADE].map, t, v, hudless);
            for (int i = 0; i < 4; i++) frame(++t, im, hudless, 0, 0);
            printf(" the sixth:\n"), judge(im[MADE].map, t, v, hudless);
        }
        printf(" a cut, the second frame after it, with a 1024x576 scene:\n");
        frame(20, small, 1, 1, 0), frame(21, small, 1, 0, 0), judge(im[MADE].map, 21, v, 1);
        check(vk_ffx_open(&c, v, W, H, fmt, 1024, 576, &never) == v, "a smaller scene asked for a new context");
        if (timing) {
            double g = 0, r = 0;
            frame(22, im, 1, 1, 0);
            for (int i = 0; i < 200; i++) {
                frame(22, im, 1, 0, 1);
                if (i >= 20) g += gpu_ms, r += cpu_ms;
            }
            printf(" GPU %.3f ms, recording %.3f ms a frame (mean of 180)\n", g / 180, r / 180);
        }
        if (v == 4 && destroy4) vkDeviceWaitIdle(dev), printf(" destroy: %u\n", F.api->destroy(&F.cur->ctx, NULL)), memset(F.v4, 0, sizeof F.v4);
    }
    vkDeviceWaitIdle(dev);
    // off and on again, as the setting does while the game runs
    for (int i = 0; i < 4 && !only; i++) {
        vk_ffx_close(&c);
        check(!F.v3.ctx, "FSR 3 kept its context");
        check(open_wait(&c, 3 + (i & 1), 0, 0) >= 3, "it did not come back");
    }
    // other picture sizes: FSR 4 keeps a context for each of the first ones, then FSR 3 takes over
    if (!only && F.id[4]) {
        const uint32_t w0 = W, h0 = H;
        for (int i = 1; i <= FSR4_MAX; i++)
            W = w0 - 256 * (uint32_t)i, H = h0 - 144 * (uint32_t)i, check(open_wait(&c, 4, 0, 0) == (i < FSR4_MAX ? 4 : 3), "wrong version at another size");
        W = w0, H = h0;
        check(vk_ffx_open(&c, 4, W, H, fmt, 0, 0, &never) == 4 && !F.v3.ctx, "the first size's context was not kept");
    }
    vk_ffx_release(&c);
    for (int i = 0; i < IMAGES; i++) free_img(&im[i]);
    free_img(&small[DEPTH]), free_img(&small[MOTION]);
    vkDestroyQueryPool(dev, stamps, NULL), vkDestroyCommandPool(dev, pool, NULL);
    printf("validation: %d errors, and %d about AMD's own shaders\n", n_errors, n_shader_errors);
    check(!n_errors, "validation errors");
    int before = n_errors;
    n_errors = 1000;   // the layer now lists what the FSR 4 context still has: counted, not printed
    vkDestroyDevice(dev, NULL);
    if (n_errors > 1000) printf("(%d reports of objects that outlive the device: the FSR 4 context, as intended)\n", n_errors - 1000);
    n_errors = before;
    if (failures) printf("FAILED: %d\n", failures);
    else printf("ok\n");
    return failures != 0;
}
