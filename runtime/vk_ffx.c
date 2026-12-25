// AMD's FSR frame generation (vk_ffx.h): the calls into AMD's FidelityFX DLLs. Their headers are in third_party/fidelityfx
// (MIT); the DLLs are not part of this project. AMD's swapchain is not used: vk_framegen.c paces and presents.
//
// The order of a frame, as AMD's documentation gives it: configure (with the picture without the HUD), prepare (depth,
// motion, camera), generate. Each context counts its own frames, because a frame number that does not go up by exactly one
// throws its history away.
//
// Contexts of version 4 are never destroyed. ffxDestroyContext of 4.0.2 with AMD's driver 26.11.2 (RX 9070 XT) makes
// amdihk64.dll, a part of the driver, write four bytes past the end of a heap block, every time; now and then that ends
// the process with 0xC0000374. Found with a hardware watchpoint; tests/ffx_framegen.c --destroy4 still does it, 3.1.6 does
// not. So a context is kept until the process ends and used again for its size (about 600 MB of graphics memory at
// 2560x1440), and after FSR4_MAX sizes version 3 takes over. The device may be destroyed, or lost, with such a context
// around: nothing calls into it afterwards.
#include "vk_ffx.h"

#include <stdio.h>
#include <string.h>

#include "cfg.h"
#include "host.h"
#include "platform/platform.h"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunknown-pragmas"   // AMD's own warning pragmas, for other compilers
#include "third_party/fidelityfx/api/include/vk/ffx_api_vk.h"
#include "third_party/fidelityfx/framegeneration/include/ffx_framegeneration.h"
#pragma clang diagnostic pop

#define FSR4_MAX 4

// One context and what its creation was described with: AMD keeps the pointers, so the structs live as long as it does.
typedef struct {
    ffxContext ctx;
    int ready;
    uint32_t w, h, rw, rh;   // the picture's size, the largest render size
    int hdr;                 // the picture is PQ in RGB10A2, not sRGB in RGBA8
    uint64_t frame;          // of the last vk_ffx_record
    struct ffxCreateContextDescFrameGeneration desc;
    struct ffxCreateContextDescFrameGenerationVersion ver;
    struct ffxCreateBackendVKDesc vk;
    struct ffxOverrideVersion pick;
} Context;

static struct {
    PfnFfxCreateContext create;
    PfnFfxDestroyContext destroy;
    PfnFfxConfigure configure;
    PfnFfxQuery query;
    PfnFfxDispatch dispatch;
    int loaded;              // the DLLs were looked for: 1 found, -1 not
    uint64_t id[5];          // AMD's id of versions 3 and 4; 0: not here, or it failed
    char name[5][32];
    Context v3, v4[FSR4_MAX], *cur;
    int cur_v, said;         // said: bits of the reasons already logged
    // the thread that loads and creates: while busy, everything above except cur belongs to it
    PlatThread *thread;
    volatile int32_t busy;
    VkCtx *c;
    int want, hdr;
    uint32_t w, h, rw, rh;
} F;
enum { SAY_NO4 = 1, SAY_NONE = 2, SAY_FULL = 4 };

static int load(void) {
    static const wchar_t *const names[] = {L"amd_fidelityfx_framegeneration_vk.dll", L"amd_fidelityfx_loader_vk.dll"};
    wchar_t dir[MAX_PATH], path[MAX_PATH + 64];
    DWORD n = GetModuleFileNameW(NULL, dir, MAX_PATH);
    wchar_t *end = n && n < MAX_PATH ? wcsrchr(dir, L'\\') : NULL;
    if (!end) return 0;
    *end = 0;
    HMODULE dll = NULL;
    // By full path only, never from the current folder or PATH. The loader takes a DLL that is loaded already, so the one
    // it needs goes first. What they import may come from their own folder or from Windows.
    for (int i = 0; i < 2; i++) {
        _snwprintf(path, MAX_PATH + 64, L"%ls\\fsr\\%ls", dir, names[i]);
        if (GetFileAttributesW(path) == INVALID_FILE_ATTRIBUTES) {
            rt_log("fg: fsr: %ls is not in the folder \"fsr\" next to the program", names[i]);
            return 0;
        }
        dll = LoadLibraryExW(path, NULL, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!dll) {
            rt_log("fg: fsr: %ls could not be loaded (Windows error %lu; 126: a DLL it needs is missing, for AMD's that is the "
                   "Visual C++ runtime)", names[i], GetLastError());
            return 0;
        }
    }
    F.create = (PfnFfxCreateContext)(void *)GetProcAddress(dll, "ffxCreateContext");
    F.destroy = (PfnFfxDestroyContext)(void *)GetProcAddress(dll, "ffxDestroyContext");
    F.configure = (PfnFfxConfigure)(void *)GetProcAddress(dll, "ffxConfigure");
    F.query = (PfnFfxQuery)(void *)GetProcAddress(dll, "ffxQuery");
    F.dispatch = (PfnFfxDispatch)(void *)GetProcAddress(dll, "ffxDispatch");
    if (!F.create || !F.destroy || !F.configure || !F.query || !F.dispatch) {
        rt_log("fg: fsr: amd_fidelityfx_loader_vk.dll lacks the functions this program calls");
        return 0;
    }
    // Which versions the DLL has for this GPU: 4 is listed only where it runs. The first call asks for the number.
    VkDeviceContext dev = {F.c->device, F.c->phys, vkGetDeviceProcAddr};
    uint64_t count = 0, ids[16];
    const char *vname[16];
    struct ffxQueryDescGetVersions q = {.header.type = FFX_API_QUERY_DESC_TYPE_GET_VERSIONS,
                                        .createDescType = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION,
                                        .device = &dev, .outputCount = &count};
    ffxReturnCode_t r = F.query(NULL, &q.header);
    if (count > 16) count = 16;
    q.versionIds = ids, q.versionNames = vname;
    if (r == FFX_API_RETURN_OK && count) r = F.query(NULL, &q.header);
    if (r != FFX_API_RETURN_OK || !count) {
        rt_log("fg: fsr: no frame generation for this GPU in AMD's DLL (%u)", (unsigned)r);
        return 0;
    }
    for (uint64_t i = 0; i < count && i < 16; i++) {
        int v = vname[i] && vname[i][1] == '.' ? vname[i][0] - '0' : 0;
        if ((v != 3 && v != 4) || F.id[v]) continue;   // the newest comes first
        F.id[v] = ids[i];
        snprintf(F.name[v], sizeof F.name[v], "%s", vname[i]);
    }
    rt_log("fg: fsr: AMD's DLL has FSR 3: %s, FSR 4: %s", F.id[3] ? F.name[3] : "no", F.id[4] ? F.name[4] : "not for this GPU");
    return 1;
}

static int pick(int want) { return want == 4 && F.id[4] ? 4 : F.id[3] ? 3 : 0; }

static int fits(const Context *x, uint32_t w, uint32_t h, int hdr, uint32_t rw, uint32_t rh) {
    return x->ready && x->w == w && x->h == h && x->hdr == hdr && x->rw >= rw && x->rh >= rh;
}

static uint32_t surface(int hdr) { return hdr ? FFX_API_SURFACE_FORMAT_R10G10B10A2_UNORM : FFX_API_SURFACE_FORMAT_R8G8B8A8_UNORM; }

static void worker(void *arg) {
    (void)arg;
    if (!F.loaded) F.loaded = load() ? 1 : -1;
    int v = F.loaded > 0 ? pick(F.want) : 0;
    Context *x = v == 3 ? &F.v3 : NULL;
    for (int i = 0; v == 4 && i < FSR4_MAX && !x; i++)
        if (!F.v4[i].ctx) x = &F.v4[i];
    if (x && !x->ctx) {
        *x = (Context){.w = F.w, .h = F.h, .rw = F.rw, .rh = F.rh, .hdr = F.hdr};
        x->desc = (struct ffxCreateContextDescFrameGeneration){
            .header = {FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION, &x->ver.header}, .displaySize = {F.w, F.h},
            .flags = F.hdr ? FFX_FRAMEGENERATION_ENABLE_HIGH_DYNAMIC_RANGE : 0,
            .maxRenderSize = {F.rw, F.rh}, .backBufferFormat = surface(F.hdr)};
        x->ver = (struct ffxCreateContextDescFrameGenerationVersion){
            .header = {FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION_VERSION, &x->vk.header},
            .version = FFX_FRAMEGENERATION_VERSION};
        x->vk = (struct ffxCreateBackendVKDesc){.header = {FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_VK, &x->pick.header},
                                                .deviceContext = {F.c->device, F.c->phys, vkGetDeviceProcAddr}};
        x->pick = (struct ffxOverrideVersion){.header = {FFX_API_DESC_TYPE_OVERRIDE_VERSION, NULL}, .versionId = F.id[v]};
        uint64_t t0 = plat_now_ns();
        ffxReturnCode_t r = F.create(&x->ctx, &x->desc.header, NULL);
        if (r == FFX_API_RETURN_OK) {
            x->ready = 1;
            rt_log("fg: fsr: FSR %s ready at %ux%u%s (%.1f s)", F.name[v], x->w, x->h, x->hdr ? " HDR" : "", (double)(plat_now_ns() - t0) / 1e9);
        } else {
            rt_log("fg: fsr: FSR %s could not be set up at %ux%u (%u): off for this session", F.name[v], x->w, x->h, (unsigned)r);
            x->ctx = NULL;
            F.id[v] = 0;
        }
    }
    __atomic_store_n(&F.busy, 0, __ATOMIC_RELEASE);
}

static int busy(void) {
    if (__atomic_load_n(&F.busy, __ATOMIC_ACQUIRE)) return 1;
    if (F.thread) plat_thread_join(F.thread), F.thread = NULL;
    return 0;
}

static void drop3(VkCtx *c, int idle) {
    if (!F.v3.ctx) return;
    if (!idle) {   // earlier frames may still run on it
        vk_queue_lock();
        vkDeviceWaitIdle(c->device);
        vk_queue_unlock();
    }
    if (F.cur == &F.v3) F.cur = NULL, F.cur_v = 0;
    F.destroy(&F.v3.ctx, NULL);
    memset(&F.v3, 0, sizeof F.v3);
}

static int use(Context *x, int v) {
    F.cur = x, F.cur_v = v;
    return v;
}

int vk_ffx_open(VkCtx *c, int want, uint32_t w, uint32_t h, VkFormat fmt, uint32_t rw, uint32_t rh, int *never) {
    const int hdr = fmt == VK_FORMAT_A2B10G10R10_UNORM_PACK32;
    *never = 0;
    F.cur = NULL, F.cur_v = 0;
    if (busy()) return 0;
    if (rw < w) rw = w;   // the scene's size changes while it loads: a context takes any up to the one it was made for
    if (rh < h) rh = h;
    int v = want;
    if (F.loaded) {
        v = pick(want);
        if (v && v != want && !(F.said & SAY_NO4)) F.said |= SAY_NO4, rt_log("fg: fsr: FSR 4 is not available here: FSR 3 instead");
    }
    if (v == 4) {
        int free4 = 0;
        for (int i = 0; i < FSR4_MAX; i++) {
            if (fits(&F.v4[i], w, h, hdr, rw, rh)) {
                drop3(c, 0);
                return use(&F.v4[i], 4);
            }
            free4 |= !F.v4[i].ctx;
        }
        if (!free4) {
            if (!(F.said & SAY_FULL)) F.said |= SAY_FULL, rt_log("fg: fsr: %d picture sizes or formats with FSR 4 so far: FSR 3 for further ones", FSR4_MAX);
            v = want = F.id[3] ? 3 : 0;
        }
    }
    if (!v) {
        if (!(F.said & SAY_NONE)) F.said |= SAY_NONE, rt_log("fg: fsr: not available: the built-in 2x makes the frames instead");
        drop3(c, 0);
        *never = 1;
        return 0;
    }
    if (v == 3 && fits(&F.v3, w, h, hdr, rw, rh)) return use(&F.v3, 3);
    drop3(c, 0);   // another size or format, or version 4 takes its place
    F.c = c, F.want = want, F.w = w, F.h = h, F.rw = rw, F.rh = rh, F.hdr = hdr;
    F.busy = 1;
    F.thread = plat_thread_new(worker, NULL, "fsr setup");
    if (!F.thread) F.busy = 0, F.loaded = -1, F.id[3] = F.id[4] = 0;
    return 0;
}

static struct FfxApiResource resource(VkImage img, uint32_t format, uint32_t w, uint32_t h, uint32_t usage) {
    // "unordered access" is AMD's name for GENERAL: its code moves the image out of that layout and back
    return (struct FfxApiResource){.resource = (void *)img, .state = FFX_API_RESOURCE_STATE_UNORDERED_ACCESS,
                                   .description = {.type = FFX_API_RESOURCE_TYPE_TEXTURE2D, .format = format, .width = w,
                                                   .height = h, .depth = 1, .mipCount = 1, .usage = usage}};
}

int vk_ffx_record(VkCommandBuffer cb, const VkFrameInputs *in, VkImage color, VkImage made, float ms, int reset) {
    Context *x = F.cur;
    if (!x) return 0;
    const uint32_t ro = FFX_API_RESOURCE_USAGE_READ_ONLY, rgba = surface(x->hdr);
    const struct FfxApiRect2D all = {0, 0, (int32_t)x->w, (int32_t)x->h};
    const uint64_t frame = ++x->frame;
    struct ffxConfigureDescFrameGeneration cfg = {
        .header.type = FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION, .frameGenerationEnabled = true,
        .flags = FFX_FRAMEGENERATION_FLAG_NO_SWAPCHAIN_CONTEXT_NOTIFY, .generationRect = all, .frameID = frame};
    if (vk_ffx_hudless_ok(in, x->w, x->h, x->hdr ? VK_FORMAT_A2B10G10R10_UNORM_PACK32 : VK_FORMAT_R8G8B8A8_UNORM)) cfg.HUDLessColor = resource(in->hudless.image, rgba, x->w, x->h, ro);
    struct ffxDispatchDescFrameGenerationPrepareV2 prep = {
        .header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION_PREPARE_V2, .frameID = frame,
        .flags = FFX_FRAMEGENERATION_FLAG_NO_SWAPCHAIN_CONTEXT_NOTIFY, .commandList = cb,
        .renderSize = {in->depth.w, in->depth.h}, .jitterOffset = {in->jitter[0], in->jitter[1]}, .motionVectorScale = {1, 1},
        .frameTimeDelta = ms, .reset = reset != 0, .cameraNear = in->near_z, .cameraFar = in->far_z,
        .cameraFovAngleVertical = in->fov_y, .viewSpaceToMetersFactor = 1,
        .depth = resource(in->depth.image, FFX_API_SURFACE_FORMAT_R32_FLOAT, in->depth.w, in->depth.h, ro),
        .motionVectors = resource(in->motion.image, FFX_API_SURFACE_FORMAT_R16G16_FLOAT, in->motion.w, in->motion.h, ro)};
    memcpy(prep.cameraPosition, in->pos, sizeof in->pos);
    memcpy(prep.cameraUp, in->up, sizeof in->up);
    memcpy(prep.cameraRight, in->right, sizeof in->right);
    memcpy(prep.cameraForward, in->forward, sizeof in->forward);
    ffxDispatchDescFrameGeneration gen = {
        .header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION, .commandList = cb,
        .presentColor = resource(color, rgba, x->w, x->h, ro),
        .outputs = {resource(made, rgba, x->w, x->h, FFX_API_RESOURCE_USAGE_UAV)}, .numGeneratedFrames = 1, .reset = reset != 0,
        .backbufferTransferFunction = x->hdr ? FFX_API_BACKBUFFER_TRANSFER_FUNCTION_PQ : FFX_API_BACKBUFFER_TRANSFER_FUNCTION_SRGB,
        .minMaxLuminance = {0, x->hdr ? (float)cfg_double("TOTK_HDR_PEAK_NITS") : 200},
        .generationRect = all, .frameID = frame};
    const char *what = "configure";
    ffxReturnCode_t r = F.configure(&x->ctx, &cfg.header);
    if (r == FFX_API_RETURN_OK) what = "prepare", r = F.dispatch(&x->ctx, &prep.header);
    if (r == FFX_API_RETURN_OK) what = "generate", r = F.dispatch(&x->ctx, &gen.header);
    if (r == FFX_API_RETURN_OK) return 1;
    rt_log("fg: fsr: FSR %s failed at %s (%u): off for this session", F.name[F.cur_v], what, (unsigned)r);
    F.id[F.cur_v] = 0;   // the next vk_ffx_open takes another version, or none
    F.cur = NULL, F.cur_v = 0;
    return 0;
}

void vk_ffx_close(VkCtx *c) {
    F.cur = NULL, F.cur_v = 0;
    if (!busy()) drop3(c, 0);
}

void vk_ffx_release(VkCtx *c) {
    if (F.thread) {
        if (__atomic_load_n(&F.busy, __ATOMIC_ACQUIRE)) rt_log("fg: fsr: the exit waits for AMD's set-up");
        plat_thread_join(F.thread);
        F.thread = NULL;
    }
    F.cur = NULL, F.cur_v = 0;
    drop3(c, 1);
    memset(F.v4, 0, sizeof F.v4);   // left alone, see the top; the device they belong to goes now
}

#else   // AMD ships the DLLs for Windows only

int vk_ffx_open(VkCtx *c, int want, uint32_t w, uint32_t h, VkFormat fmt, uint32_t rw, uint32_t rh, int *never) {
    static int said;
    (void)c, (void)want, (void)w, (void)h, (void)fmt, (void)rw, (void)rh;
    if (!said) said = 1, rt_log("fg: fsr: only on Windows: the built-in 2x makes the frames instead");
    *never = 1;
    return 0;
}
int vk_ffx_record(VkCommandBuffer cb, const VkFrameInputs *in, VkImage color, VkImage made, float ms, int reset) {
    (void)cb, (void)in, (void)color, (void)made, (void)ms, (void)reset;
    return 0;
}
void vk_ffx_close(VkCtx *c) { (void)c; }
void vk_ffx_release(VkCtx *c) { (void)c; }
#endif
