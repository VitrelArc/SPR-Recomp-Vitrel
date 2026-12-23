// Vertex repack planning and the shader-input analysis behind it (vertex_narrow_test.py puts the production code in).
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "spirv_rewrite.h"
#include "vk.h"

struct GfxShader { uint32_t w[256]; uint64_t n; };   // a vertex module: Locations 0 and 1 are vec4 Inputs
static const uint32_t LOC1 = 11;                      // the Input at Location 1, also an OpExtInst number below

const uint32_t *gfx_shader_spirv(const GfxShader *s, uint64_t *words) { *words = s->n; return s->w; }
uint64_t gfx_shader_spirv_fnv(const GfxShader *s) {
    uint64_t h = 0xcbf29ce484222325ull;
    for (uint64_t i = 0; i < s->n; i++) h = (h ^ s->w[i]) * 0x100000001b3ull;
    return h;
}
uint32_t gfx_shader_inputs(const GfxShader *s, GfxShaderIo io[32]) { (void)s, (void)io; return 3; }
VkFormat vk_vertex_format(int f, int *type) {
    (void)type;
    switch (f) {
    case NVN_FORMAT_R32F: return VK_FORMAT_R32_SFLOAT;
    case NVN_FORMAT_R32UI: return VK_FORMAT_R32_UINT;
    case NVN_FORMAT_RG32F: return VK_FORMAT_R32G32_SFLOAT;
    case NVN_FORMAT_RGB32F: return VK_FORMAT_R32G32B32_SFLOAT;
    case NVN_FORMAT_RGBA32F: return VK_FORMAT_R32G32B32A32_SFLOAT;
    case NVN_FORMAT_RGBA32UI: return VK_FORMAT_R32G32B32A32_UINT;
    case NVN_FORMAT_RGBA16F: return VK_FORMAT_R16G16B16A16_SFLOAT;
    default: return VK_FORMAT_UNDEFINED;
    }
}

/* PRODUCTION */

static int failed, checks;
#define CHECK(c) (checks++, (c) ? (void)0 : (void)(failed++, printf("line %d: %s\n", __LINE__, #c)))
#define EMIT(s, op, ...) emit(s, op, (const uint32_t[]){__VA_ARGS__}, sizeof((const uint32_t[]){__VA_ARGS__}) / 4)
static void emit(GfxShader *s, uint32_t op, const uint32_t *a, size_t n) {
    s->w[s->n++] = (uint32_t)(n + 1) << 16 | op;
    memcpy(s->w + s->n, a, n * 4), s->n += n;
}

enum { READ_NOTHING, READ_X, READ_Y, READ_XW, READ_CHOSEN, READ_WHOLE, READ_PASSED, READ_COPIED, LOC_PACKED, LOC_TWICE };
static GfxShader *shader(int read) {
    GfxShader *s = calloc(1, sizeof *s);
    const uint32_t head[5] = {0x07230203, 0x00010300, 0, 64, 0};
    memcpy(s->w, head, sizeof head), s->n = 5;
    EMIT(s, 15, 0, 40, 0x6e69616d, 0, 10, LOC1);       // OpEntryPoint names the Inputs: not a read
    EMIT(s, 71, 10, 30, 0);
    EMIT(s, 71, LOC1, 30, 1);
    if (read == LOC_PACKED) EMIT(s, 71, LOC1, 31, 1);
    if (read == LOC_TWICE) EMIT(s, 71, 12, 30, 1);
    EMIT(s, 22, 3, 32);
    EMIT(s, 23, 4, 3, 4);
    EMIT(s, 21, 5, 32, 0);
    for (uint32_t c = 0; c < 4; c++) EMIT(s, 43, 5, 20 + c, c);
    EMIT(s, 43, 5, 24, LOC1);                          // a constant whose value is the Input's id
    EMIT(s, 32, 6, 1, 4);
    EMIT(s, 59, 6, 10, 1);
    EMIT(s, 59, 6, LOC1, 1);
    if (read == LOC_TWICE) EMIT(s, 59, 6, 12, 1);
    EMIT(s, 54, 2, 40, 0, 7);
    EMIT(s, 65, 8, 41, 10, 20);                        // Location 0 .x
    EMIT(s, 12, 3, 42, 1, LOC1, 41);                   // OpExtInst number 11
    EMIT(s, 81, 3, 43, 42, LOC1);                      // OpCompositeExtract index 11
    if (read == READ_X || read == READ_XW || read >= LOC_PACKED) EMIT(s, 65, 8, 44, LOC1, 20);
    if (read == READ_Y) EMIT(s, 66, 8, 44, LOC1, 21);
    if (read == READ_XW) EMIT(s, 65, 8, 45, LOC1, 23);
    if (read == READ_CHOSEN) EMIT(s, 65, 8, 44, LOC1, 43);
    if (read == READ_WHOLE) EMIT(s, 61, 4, 44, LOC1);
    if (read == READ_PASSED) EMIT(s, 57, 4, 44, 50, LOC1);
    if (read == READ_COPIED) EMIT(s, 83, 6, 44, LOC1);
    EMIT(s, 56, 0);
    return s;
}

typedef struct { uint32_t fmt, off; } At;
static VkPipeState state(int read, At a0, At a1, uint32_t stride) {
    VkPipeState s;
    memset(&s, 0, sizeof s);
    s.vs = shader(read);
    va_st v0 = {a0.fmt, a0.off, 0}, v1 = {a1.fmt, a1.off, 0};
    memcpy(&s.vattr[0], &v0, 4), memcpy(&s.vattr[1], &v1, 4);
    s.vstream[0].stride = stride;
    return s;
}
static va_st attr(const VkPipeState *s, int l) { va_st v; memcpy(&v, &s->vattr[l], 4); return v; }

int main(void) {
    static const struct { int read; uint32_t mask; } reads[] = {
        {READ_NOTHING, 0}, {READ_X, 1}, {READ_Y, 2}, {READ_XW, 9}, {READ_CHOSEN, 15}, {READ_WHOLE, 15}, {READ_PASSED, 15},
        {READ_COPIED, 15}, {LOC_PACKED, 15}, {LOC_TWICE, 15}};
    for (size_t i = 0; i < sizeof reads / sizeof *reads; i++) {
        const GfxShader *s = shader(reads[i].read);
        uint32_t got = spirv_input_components(s->w, s->n, 1);
        if (got != reads[i].mask) printf("read %d: mask %u, not %u\n", reads[i].read, got, reads[i].mask);
        CHECK(got == reads[i].mask);
        CHECK(spirv_input_components(s->w, s->n, 7) == 15);          // no such Input
        for (uint64_t n = 0; n < s->n; n++) {                        // a cut module never claims less than it could read
            uint32_t cut = spirv_input_components(s->w, n, 1);
            CHECK(cut == 15 || (cut & ~reads[i].mask) == 0);
        }
    }
    const uint64_t even[16] = {0x1000}, odd[16] = {0x1002};
    const At pos = {NVN_FORMAT_RGBA32F, 0}, weight = {NVN_FORMAT_RGBA32F, 12};
    VkVtxRepack r;

    VkPipeState s = state(READ_X, pos, weight, 16);                 // the fog mesh: no copy, one float
    CHECK(!vk_pipeline_vertex_repack(&s, even, 0, 1, &r) && r.narrowed == 2 && s.vstream[0].stride == 16);
    CHECK(attr(&s, 1).fmt == NVN_FORMAT_R32F && attr(&s, 1).offset == 12 && attr(&s, 1).stream == 0);
    CHECK(attr(&s, 0).fmt == NVN_FORMAT_RGBA32F && attr(&s, 0).offset == 0);
    s = state(READ_X, pos, weight, 16);                             // switched off: copied, as before
    CHECK(vk_pipeline_vertex_repack(&s, even, 0, 0, &r) == 1 && !r.narrowed && s.vstream[0].stride == 32);
    CHECK(r.nmove[0] == 1 && r.move[0][0].from == 12 && r.move[0][0].to == 16 && r.move[0][0].size == 16);
    static const int needs[] = {READ_Y, READ_XW, READ_CHOSEN, READ_WHOLE, READ_PASSED, READ_COPIED, LOC_PACKED};
    for (size_t i = 0; i < sizeof needs / sizeof *needs; i++) {     // reads past the vertex: still copied
        s = state(needs[i], pos, weight, 16);
        CHECK(vk_pipeline_vertex_repack(&s, even, 0, 1, &r) == 1 && !r.narrowed && s.vstream[0].stride == 32);
        CHECK(attr(&s, 1).fmt == NVN_FORMAT_RGBA32F && attr(&s, 1).offset == 16);
    }
    s = state(READ_X, pos, (At){NVN_FORMAT_RGBA32UI, 12}, 16);      // integers stay integers
    CHECK(!vk_pipeline_vertex_repack(&s, even, 0, 1, &r) && attr(&s, 1).fmt == NVN_FORMAT_R32UI);
    s = state(READ_X, pos, weight, 16);                             // a misaligned stream is copied either way
    CHECK(vk_pipeline_vertex_repack(&s, odd, 0, 1, &r) == 1 && s.vstream[0].stride == 16);
    s = state(READ_X, pos, (At){NVN_FORMAT_RGBA32F, 10}, 16);       // misaligned and past the end: moved
    CHECK(vk_pipeline_vertex_repack(&s, even, 0, 1, &r) == 1 && r.move[0][0].from == 10 && attr(&s, 1).offset == 16);
    s = state(READ_X, pos, (At){NVN_FORMAT_RGBA16F, 12}, 16);       // 16-bit components: not narrowed
    CHECK(vk_pipeline_vertex_repack(&s, even, 0, 1, &r) == 1 && !r.narrowed);
    s = state(READ_X, pos, weight, 16);                             // the copy tests still copy
    CHECK(vk_pipeline_vertex_repack(&s, even, 1, 1, &r) == 1 && !r.narrowed);
    VkVtxRepack q;                                                  // the 69-byte vertices: the same plan either way
    VkPipeState a = state(READ_X, pos, (At){NVN_FORMAT_RGBA32F, 40}, 69), b = a;
    CHECK(vk_pipeline_vertex_repack(&a, even, 0, 0, &r) == 1 && vk_pipeline_vertex_repack(&b, even, 0, 1, &q) == 1);
    CHECK(!memcmp(&r, &q, sizeof r) && !memcmp(&a, &b, sizeof a) && a.vstream[0].stride == 72);
    s = state(READ_X, pos, (At){NVN_FORMAT_RGBA32F, 16}, 32);       // nothing wrong: untouched
    CHECK(!vk_pipeline_vertex_repack(&s, even, 0, 1, &r) && !r.narrowed && attr(&s, 1).fmt == NVN_FORMAT_RGBA32F);
    printf("%d checks, %d failed\n", checks, failed);
    return failed != 0;
}
