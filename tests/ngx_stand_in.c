// A stand-in for NVIDIA's NGX core (_nvngx.dll), to run the DLSS path of runtime/vk_dlss.c without an NVIDIA GPU: it has the
// exports and the parameter object that file uses, checks what it is given, and "upscales" with a linear blit. It says
// nothing about how DLSS looks. No code or value of NVIDIA's is in it beyond the names and types vk_dlss.c passes.
//
//   clang -shared -O2 -o ngx_stand_in.dll tests/ngx_stand_in.c -lvulkan-1
//
// Used in the game: DKB_NGX_CORE=<its full path>, any file named nvngx_dlss.dll next to the program, and DLSS chosen.
// What it finds goes to stderr, or to the file NGX_STAND_IN_LOG names. tests/upscale_record.c uses it without the game.
#include <math.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vulkan/vulkan.h>

#define API __declspec(dllexport)
enum { OK = 1, BAD = (int)0xBAD00005 };

typedef struct {
    VkImageView view;
    VkImage image;
    VkImageSubresourceRange range;
    VkFormat format;
    uint32_t width, height, type;
    uint8_t read_write;
} Resource;
typedef struct { char name[64]; int kind; void *p; double v; } Entry;   // kind: 0 pointer, 3 int, 4 unsigned, 6 float
typedef struct { void *const *vtable; Entry e[64]; int n; } Param;
typedef struct { uint32_t w, h, ow, oh; int flags, alive; } Feature;

static Feature features[64];
static int n_features;
API int stand_in_errors, stand_in_evaluations, stand_in_resets, stand_in_alive;
API float stand_in_jitter[2];

static void say(int bad, const char *fmt, ...) {
    static FILE *f;
    if (!f) f = getenv("NGX_STAND_IN_LOG") ? fopen(getenv("NGX_STAND_IN_LOG"), "w") : stderr;
    if (!f) f = stderr;
    if (bad && ++stand_in_errors > 50) return;
    va_list a;
    va_start(a, fmt);
    fprintf(f, "ngx stand-in: %s", bad ? "ERROR: " : "");
    vfprintf(f, fmt, a);
    fputc('\n', f), fflush(f);
    va_end(a);
}

static Entry *entry(Param *p, const char *name, int add) {
    for (int i = 0; i < p->n; i++)
        if (!strcmp(p->e[i].name, name)) return &p->e[i];
    if (!add) return NULL;
    if (p->n == 64) return say(1, "more than 64 parameters"), &p->e[0];
    snprintf(p->e[p->n].name, sizeof p->e[0].name, "%s", name);
    return &p->e[p->n++];
}
static void set_ptr(Param *p, const char *n, void *v) { Entry *e = entry(p, n, 1); e->kind = 0, e->p = v; }
static void set_i(Param *p, const char *n, int v) { Entry *e = entry(p, n, 1); e->kind = 3, e->v = v; }
static void set_u(Param *p, const char *n, unsigned v) { Entry *e = entry(p, n, 1); e->kind = 4, e->v = v; }
static void set_f(Param *p, const char *n, float v) { Entry *e = entry(p, n, 1); e->kind = 6, e->v = v; }
static int get_i(Param *p, const char *n, int *v) { Entry *e = entry(p, n, 0); return e ? (*v = (int)e->v, OK) : BAD; }
static void nothing(void) { say(1, "a parameter call of a type vk_dlss.c does not use"); }
static void *const vtable[17] = {set_ptr, nothing, nothing, set_i, set_u, nothing, set_f, nothing, nothing, nothing, nothing, get_i,
                                 nothing, nothing, nothing, nothing, nothing};

static double num(Param *p, const char *name, int kind) {
    Entry *e = entry(p, name, 0);
    if (!e || e->kind != kind) return say(1, "%s is %s", name, e ? "of the wrong type" : "missing"), -1e9;
    return e->v;
}

API int NVSDK_NGX_VULKAN_RequiredExtensions(unsigned *ni, const char ***i, unsigned *nd, const char ***d) {
    static const char *dev[] = {VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME};
    *ni = 0, *i = NULL, *nd = 1, *d = dev;
    return OK;
}
API int NVSDK_NGX_VULKAN_Init_Ext2(unsigned long long id, const wchar_t *dir, VkInstance i, VkPhysicalDevice p, VkDevice d,
                                   PFN_vkGetInstanceProcAddr gi, PFN_vkGetDeviceProcAddr gd, uint32_t version, const void *info) {
    (void)info;
    if (!id || !dir || !i || !p || !d || !gi || !gd) say(1, "Init got an empty argument");
    say(0, "init, data path %ls, version %#x", dir, version);
    return OK;
}
API int NVSDK_NGX_VULKAN_AllocateParameters(Param **p) {
    *p = calloc(1, sizeof **p);
    (*p)->vtable = vtable;
    return OK;
}
API int NVSDK_NGX_VULKAN_GetCapabilityParameters(Param **p) {
    NVSDK_NGX_VULKAN_AllocateParameters(p);
    set_i(*p, "SuperSampling.Available", 1);
    return OK;
}
API int NVSDK_NGX_VULKAN_DestroyParameters(Param *p) { return free(p), OK; }
API int NVSDK_NGX_VULKAN_CreateFeature1(VkDevice d, VkCommandBuffer cb, uint32_t kind, Param *p, void **out) {
    if (!d || !cb || kind != 1 || n_features == 64) return say(1, "CreateFeature1: device %p, buffer %p, feature %u", (void *)d, (void *)cb, kind), BAD;
    Feature *f = &features[n_features++];
    *f = (Feature){(uint32_t)num(p, "Width", 4), (uint32_t)num(p, "Height", 4), (uint32_t)num(p, "OutWidth", 4),
                   (uint32_t)num(p, "OutHeight", 4), (int)num(p, "DLSS.Feature.Create.Flags", 3), 1};
    say(0, "feature %ux%u -> %ux%u, mode %d, flags %#x", f->w, f->h, f->ow, f->oh, (int)num(p, "PerfQualityValue", 3), f->flags);
    if (!(f->flags & 2)) say(1, "motion vectors are said to have the output's size");
    stand_in_alive++;
    *out = f;
    return OK;
}
API int NVSDK_NGX_VULKAN_ReleaseFeature(void *h) {
    Feature *f = h;
    if (!f->alive) say(1, "a feature was released twice");
    f->alive = 0, stand_in_alive--;
    return OK;
}
API int NVSDK_NGX_VULKAN_Shutdown1(VkDevice d) {
    (void)d;
    say(stand_in_alive != 0, "shutdown after %d evaluations, %d resets; %d features left", stand_in_evaluations, stand_in_resets, stand_in_alive);
    return OK;
}

static Resource *image(Param *p, const char *name, uint32_t w, uint32_t h, int exact, int rw, VkFormat a, VkFormat b) {
    Entry *e = entry(p, name, 0);
    Resource *r = e && !e->kind ? e->p : NULL;
    if (!r || !r->view || !r->image) return say(1, "%s has no image", name), NULL;
    if (r->width < w || r->height < h || (exact && (r->width != w || r->height != h)))
        say(1, "%s is %ux%u, not %ux%u", name, r->width, r->height, w, h);
    if (r->type != 0 || r->read_write != rw || (r->format != a && r->format != b)) say(1, "%s: type %u, writable %u, format %d", name, r->type, r->read_write, (int)r->format);
    return r;
}

API int NVSDK_NGX_VULKAN_EvaluateFeature(VkCommandBuffer cb, const void *h, Param *p, void *progress) {
    const Feature *f = h;
    (void)progress;
    if (!f || !f->alive) return say(1, "a released feature is evaluated"), BAD;
    uint32_t w = (uint32_t)num(p, "DLSS.Render.Subrect.Dimensions.Width", 4), hh = (uint32_t)num(p, "DLSS.Render.Subrect.Dimensions.Height", 4);
    if (w != f->w || hh != f->h) say(1, "render size %ux%u, but the feature was made for %ux%u", w, hh, f->w, f->h);
    Resource *c = image(p, "Color", w, hh, 1, 0, VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_A2B10G10R10_UNORM_PACK32);
    Resource *o = image(p, "Output", f->ow, f->oh, 1, 1, VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_A2B10G10R10_UNORM_PACK32);
    image(p, "Depth", w, hh, 1, 0, VK_FORMAT_R32_SFLOAT, VK_FORMAT_D32_SFLOAT);
    image(p, "MotionVectors", w, hh, 1, 0, VK_FORMAT_R16G16_SFLOAT, VK_FORMAT_R16G16_SFLOAT);
    stand_in_jitter[0] = (float)num(p, "Jitter.Offset.X", 6), stand_in_jitter[1] = (float)num(p, "Jitter.Offset.Y", 6);
    if (!(fabsf(stand_in_jitter[0]) <= 0.5f && fabsf(stand_in_jitter[1]) <= 0.5f)) say(1, "jitter %f %f", stand_in_jitter[0], stand_in_jitter[1]);
    if (num(p, "MV.Scale.X", 6) != 1 || num(p, "MV.Scale.Y", 6) != 1) say(1, "motion vectors are scaled");
    if (num(p, "DLSS.Pre.Exposure", 6) != 1) say(1, "a pre-exposure");
    stand_in_resets += num(p, "Reset", 3) != 0;
    stand_in_evaluations++;
    if (!c || !o) return BAD;
    VkImageBlit b = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .srcOffsets = {{0, 0, 0}, {(int32_t)w, (int32_t)hh, 1}},
                     .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .dstOffsets = {{0, 0, 0}, {(int32_t)f->ow, (int32_t)f->oh, 1}}};
    vkCmdBlitImage(cb, c->image, VK_IMAGE_LAYOUT_GENERAL, o->image, VK_IMAGE_LAYOUT_GENERAL, 1, &b, VK_FILTER_LINEAR);
    return OK;
}
