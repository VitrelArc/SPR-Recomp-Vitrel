// The motion of what moves by itself (vk_object_motion.h).
//
// Raiders draws every solid thing of a frame into the depth buffer first, with vertex shaders that all place a vertex the
// same way: the camera (vertex constant bank c3) times a 3x4 matrix that goes straight from the mesh to the world.
//   rigid meshes     the matrix is the first three rows of c4, a block of 0x100 bytes
//   skinned meshes   attribute 6 holds one to four bone numbers, attribute 4 their weights; the bones are an array of such
//                    matrices in the last uniform bank the shader reads (c5, or c6 where c5 is the scene's own block)
// So each of those draws is noted with its matrices. The same draw of the frame before is the one with the same buffers,
// index count and shader; of several copies of one mesh, the one whose matrices are nearest. A mesh whose matrices changed
// is drawn once more into the motion image with both sets (shaders/object_motion.vert).
// What stays with the camera's motion: effects (their transform is in vertex attributes), instanced draws, a mesh that was
// not there a frame ago or was put somewhere else, and the small sway some shaders add to a vertex.
#include "vk_object_motion.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "gfx.h"
#include "host.h"
#include "object_motion_out_spv.h"
#include "object_motion_spv.h"
#include "platform/platform.h"

#define RIGID_BLOCK 0x100u
#define HEAD_ROWS 10u           // rows of object_motion.vert before the matrices
#define PLACED_ANEW 4.0f        // units in one frame; no thing of the game that keeps its place on the screen is as fast
#define STILL 1e-5f             // a smaller difference of two matrices is none
enum { BUCKETS = 1024, MAX_ROWS = 768 };

typedef struct { VkBuffer buf; VkDeviceSize off, size; uint32_t stride; } Stream;
typedef struct {
    uint64_t key;
    uint32_t at, rows, bones;   // its matrices in Frame.m, in rows
    int next;                   // in its bucket
    // to draw it again
    Stream s[3];                // position, bone numbers, weights; no buffer: none
    VkFormat fmt[3];
    VkBuffer ib;
    VkDeviceSize ib_off;
    VkIndexType ib_type;
    uint32_t count;
    int32_t base;
    uint8_t cull, cw, restart;
    VkPrimitiveTopology topo;
    int from;                   // the nearest mesh of the frame before with its key, -1: none
    float far;                  // how far its matrices are from that one's
    float claim;                // in the frame before: the smallest `far` of the meshes that found this one
} Mesh;
typedef struct {
    uint64_t frame, fence;      // the submission its buffers are good for
    Mesh *mesh;
    float (*m)[4];
    int n, cap, nrow, crow;
    int bucket[BUCKETS];        // index + 1
    struct { uint64_t addr; uint32_t at, rows; } block[BUCKETS];   // uniform blocks already in m
} Frame;
static Frame frames[2], *now = &frames[0], *before = &frames[1];

typedef struct { uint64_t key; int bank; uint32_t bones; } Kind;   // bank -1: not a mesh this file can place

typedef struct { VkFormat fmt[3]; VkPipeline pipe; } Pipe;
static struct {
    int ok;                     // -1: not set up yet
    VkDescriptorSetLayout dsl;
    VkPipelineLayout pl;
    VkShaderModule vs, fs;
    Pipe pipe[24];
    int npipe;
} P = {.ok = -1};

static struct { uint64_t frames, noted, moved, lost, ns, timed; } T;

static void *grown(void *p, int *cap, int need, size_t elem) {
    if (need <= *cap) return p;
    int n = *cap ? *cap : 256;
    while (n < need) n *= 2;
    void *q = realloc(p, (size_t)n * elem);
    if (!q) rt_fatal("vk_object_motion: out of memory");
    *cap = n;
    return q;
}

static void start(uint64_t frame, uint64_t fence) {
    if (now->frame != frame) {
        Frame *t = before;
        before = now, now = t;
    }
    now->frame = frame, now->fence = fence, now->n = now->nrow = 0;
    memset(now->bucket, 0, sizeof now->bucket), memset(now->block, 0, sizeof now->block);
}

// How the vertex shader places its vertices, from what it reads.
static Kind kind_of(const GfxShader *vs) {
    static Kind kept[256];
    uint64_t key = gfx_shader_spirv_fnv(vs) | 1;
    Kind *k = &kept[(key ^ key >> 23) % 256];
    if (k->key == key) return *k;
    *k = (Kind){key, -1, 0};
    GfxShaderIo io[32];
    uint32_t in = gfx_shader_inputs(vs, io), banks = 0;
    const GfxShaderRes *r;
    int n = gfx_shader_resources(vs, GFX_RES_UBO, &r), top = 0;
    for (int i = 0; i < n; i++)
        if (r[i].slot >= 3 && r[i].slot < 32) {
            banks |= 1u << r[i].slot;
            if (r[i].slot > top) top = r[i].slot;
        }
    if (!(in & 1) || !(banks & 1u << 3) || top < 4 || top > 6 || gfx_shader_resources(vs, GFX_RES_SSBO, &r)) return *k;
    if (!(in >> 6 & 1)) {
        if (banks & 1u << 4) k->bank = 4;
        return *k;
    }
    uint32_t bones = (uint32_t)__builtin_popcount(vk_pipeline_input_components(vs, 6));
    uint32_t weights = in >> 4 & 1 ? (uint32_t)__builtin_popcount(vk_pipeline_input_components(vs, 4)) : 0;
    if (top >= 5 && bones && (bones == 1 || weights == bones)) k->bank = top, k->bones = bones;
    return *k;
}

// The bytes the draw reads in that bank, from memory the CPU reads fast; NULL: none.
static const float *bank_bytes(const VkExec *ex, int bank, uint64_t *n, int *fixed) {
    int src;
    const void *p = vk_exec_ubo_bytes(ex, 0, bank, 0, n, &src);
    *fixed = src == VK_EXEC_UB_SNAP;
    if (!p || src == VK_EXEC_UB_SHADOW) return p;
    if (src != VK_EXEC_UB_SNAP) return NULL;
    const void *q = vk_usnap_cpu_bytes(p, *n);
    return q == p ? NULL : q;   // p is the GPU's copy: reading it back takes far too long
}

static uint64_t mix(uint64_t h, uint64_t v) { return (h ^ v) * 0x9E3779B97F4A7C15ull ^ h >> 29; }

static int stream_of(const VkPipeState *s, const VkVertexSource *v, int l, Stream *o, VkFormat *f) {
    va_st a;
    memcpy(&a, &s->vattr[l], sizeof a);
    if (!a.fmt || a.stream >= 16 || !v->vb[a.stream] || s->vstream[a.stream].divisor) return 0;
    int type;
    *f = vk_vertex_format((int)a.fmt, &type);
    if (*f == VK_FORMAT_UNDEFINED || type != (l == 6 ? GFX_TYPE_UINT : GFX_TYPE_FLOAT) || v->vsize[a.stream] <= a.offset) return 0;
    *o = (Stream){v->vb[a.stream], v->voff[a.stream] + a.offset, v->vsize[a.stream] - a.offset, s->vstream[a.stream].stride};
    return 1;
}

static void note(const VkExec *ex, uint64_t frame, const VkPipeState *s, const VkVertexSource *v) {
    if (now->frame != frame || now->fence != ex->fence) start(frame, ex->fence);
    if (!s->vs || !s->ds.dw || v->instances > 1 || s->raster_discard || s->poly.cull == 3 ||
        s->poly.mode != NVN_POLYGON_MODE_FILL)
        return;
    VkPrimitiveTopology topo = vk_pipeline_topology(s->prim);
    if (topo != VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST && topo != VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP) return;
    Kind k = kind_of(s->vs);
    if (k.bank < 0) return;
    const p_bind_buf *b = &ex->ubo[0][k.bank - 3];
    if (!k.bones && b->size != RIGID_BLOCK) return;
    Mesh m = {.bones = k.bones, .ib = v->ib, .ib_off = v->ib_off, .ib_type = v->ib_type, .count = v->count, .base = v->base,
              .cull = s->poly.cull, .cw = s->poly.front == NVN_FRONT_FACE_CW, .restart = s->prim_restart, .topo = topo};
    m.fmt[1] = VK_FORMAT_R8G8B8A8_UINT, m.fmt[2] = VK_FORMAT_R8G8B8A8_UNORM;   // where the mesh has none
    if (!stream_of(s, v, 0, &m.s[0], &m.fmt[0])) return;
    if (k.bones && !stream_of(s, v, 6, &m.s[1], &m.fmt[1])) return;
    if (k.bones > 1 && !stream_of(s, v, 4, &m.s[2], &m.fmt[2])) return;

    typeof(now->block[0]) *c = &now->block[(b->addr >> 8 ^ b->addr >> 18) % BUCKETS];
    if (c->rows && c->addr == b->addr) {
        m.at = c->at, m.rows = c->rows;   // the parts of one character share its bones
    } else {
        uint64_t n;
        int fixed;
        const float *p = bank_bytes(ex, k.bank, &n, &fixed);
        if (!p) return;
        m.rows = k.bones ? (uint32_t)(n / 16 < MAX_ROWS ? n / 16 : MAX_ROWS) / 3 * 3 : 3;
        if (m.rows < 3) return;
        now->m = grown(now->m, &now->crow, now->nrow + (int)m.rows, sizeof *now->m);
        m.at = (uint32_t)now->nrow;
        memcpy(now->m[m.at], p, m.rows * 16);
        now->nrow += (int)m.rows;
        if (fixed) c->addr = b->addr, c->at = m.at, c->rows = m.rows;   // else an update within the submission may change it
    }
    m.claim = 1e30f;
    m.key = mix(mix(mix(mix(ex->vbuf[0].address, v->index_addr), v->count), (uint32_t)v->base), gfx_shader_spirv_fnv(s->vs));
    now->mesh = grown(now->mesh, &now->cap, now->n + 1, sizeof *now->mesh);
    int *at = &now->bucket[m.key % BUCKETS];
    m.next = *at;
    now->mesh[now->n] = m;
    *at = ++now->n;
}

static int timed(uint64_t frame) { return frame % 16 == 0; }

void vk_object_motion_draw(const VkExec *ex, uint64_t frame, const VkPipeState *s, const VkVertexSource *v) {
    uint64_t t = timed(frame) ? kern_now_ns() : 0;
    note(ex, frame, s, v);
    if (t) T.ns += kern_now_ns() - t;
}

// The largest difference of two sets of matrices, or limit when it is no smaller.
static float differ(const float (*a)[4], const float (*b)[4], uint32_t rows, float limit) {
    float d = 0;
    for (uint32_t i = 0; i < rows; i++) {
        for (int k = 0; k < 4; k++) {
            float e = fabsf(a[i][k] - b[i][k]);
            if (e > d) d = e;
        }
        if (d >= limit) return limit;
    }
    return d;
}

// Every one of its matrices that changed went that far: put somewhere else rather than moved. A bone nothing uses may
// stay as it is.
static int placed_anew(const float (*a)[4], const float (*b)[4], uint32_t rows) {
    int far = 0;
    for (uint32_t i = 0; i < rows; i += 3) {
        if (differ(a + i, b + i, 3, 1e30f) < STILL) continue;
        float d = 0;
        for (int k = 0; k < 3; k++) {
            float e = fabsf(a[i + (uint32_t)k][3] - b[i + (uint32_t)k][3]);
            if (e > d) d = e;
        }
        if (d <= PLACED_ANEW) return 0;
        far = 1;
    }
    return far;
}

// The same mesh a frame ago, for every mesh of this frame.
static void find_all(void) {
    for (int i = 0; i < now->n; i++) {
        Mesh *m = &now->mesh[i];
        m->from = -1, m->far = 1e30f;
        for (int k = before->bucket[m->key % BUCKETS]; k && m->far > 0; k = before->mesh[k - 1].next) {
            const Mesh *o = &before->mesh[k - 1];
            if (o->key != m->key || o->rows != m->rows || o->bones != m->bones) continue;
            float e = differ((const float (*)[4])&now->m[m->at], (const float (*)[4])&before->m[o->at], m->rows, m->far);
            if (e < m->far) m->far = e, m->from = k - 1;
        }
        if (m->from >= 0 && m->far < before->mesh[m->from].claim) before->mesh[m->from].claim = m->far;
    }
}

// Where the mesh was a frame ago, when it moved since. NULL: it stands still, or there is nothing to compare with. A copy
// that just came into view finds a neighbour, which another mesh is nearer to: that one's place says nothing about it.
static const Mesh *moved_from(const Mesh *m) {
    const Mesh *o = m->from < 0 ? NULL : &before->mesh[m->from];
    if (!o || m->far > o->claim) return T.lost++, NULL;
    if (m->far < STILL || placed_anew((const float (*)[4])&now->m[m->at], (const float (*)[4])&before->m[o->at], m->rows)) return NULL;
    return o;
}

static int init(void) {
    if (P.ok >= 0) return P.ok;
    P.ok = 0;
    VkDevice d = vk_ctx()->device;
    const VkShaderStageFlags both = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
    VkDescriptorSetLayoutBinding b[2] = {{0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, both, NULL},
                                         {1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL}};
    VkDescriptorSetLayoutCreateInfo dci = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
                                           .flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR,
                                           .bindingCount = 2, .pBindings = b};
    VkPushConstantRange pr = {VK_SHADER_STAGE_VERTEX_BIT, 0, 16};
    VkShaderModuleCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = sizeof object_motion_spv,
                                   .pCode = object_motion_spv};
    VkShaderModuleCreateInfo fi = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
                                   .codeSize = sizeof object_motion_out_spv, .pCode = object_motion_out_spv};
    VkFormatProperties fp;
    vkGetPhysicalDeviceFormatProperties(vk_ctx()->phys, VK_FORMAT_R16G16_SFLOAT, &fp);
    if (!vk_pipeline_push_fn() || !(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT) ||
        vkCreateDescriptorSetLayout(d, &dci, NULL, &P.dsl) != VK_SUCCESS)
        goto fail;
    VkPipelineLayoutCreateInfo li = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1,
                                     .pSetLayouts = &P.dsl, .pushConstantRangeCount = 1, .pPushConstantRanges = &pr};
    if (vkCreatePipelineLayout(d, &li, NULL, &P.pl) != VK_SUCCESS || vkCreateShaderModule(d, &vi, NULL, &P.vs) != VK_SUCCESS ||
        vkCreateShaderModule(d, &fi, NULL, &P.fs) != VK_SUCCESS)
        goto fail;
    return P.ok = 1;
fail:
    rt_log("inputs: the pass for the motion of objects could not be set up: camera motion only");
    return 0;
}

// The pipeline for these vertex formats: a handful exist in the game.
static VkPipeline pipe_for(const VkFormat fmt[3]) {
    for (int i = 0; i < P.npipe; i++)
        if (!memcmp(P.pipe[i].fmt, fmt, sizeof P.pipe[i].fmt)) return P.pipe[i].pipe;
    if (P.npipe == (int)(sizeof P.pipe / sizeof *P.pipe)) return VK_NULL_HANDLE;
    uint64_t t0 = kern_now_ns();
    Pipe *o = &P.pipe[P.npipe++];
    memcpy(o->fmt, fmt, sizeof o->fmt);
    o->pipe = VK_NULL_HANDLE;
    VkPipelineShaderStageCreateInfo st[2] = {
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = P.vs, .pName = "main"},
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = P.fs, .pName = "main"}};
    VkVertexInputBindingDescription vb[3];
    VkVertexInputAttributeDescription va[3];
    for (uint32_t i = 0; i < 3; i++)
        vb[i] = (VkVertexInputBindingDescription){i, 0, VK_VERTEX_INPUT_RATE_VERTEX},
        va[i] = (VkVertexInputAttributeDescription){i, i, fmt[i], 0};
    VkPipelineVertexInputStateCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
                                               .vertexBindingDescriptionCount = 3, .pVertexBindingDescriptions = vb,
                                               .vertexAttributeDescriptionCount = 3, .pVertexAttributeDescriptions = va};
    VkPipelineInputAssemblyStateCreateInfo ia = {.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
                                                 .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
    VkPipelineViewportStateCreateInfo vp = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    VkPipelineRasterizationStateCreateInfo rs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
                                                 .polygonMode = VK_POLYGON_MODE_FILL, .lineWidth = 1.0f};
    VkPipelineMultisampleStateCreateInfo ms = {.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
                                               .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
    VkPipelineColorBlendAttachmentState at = {.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT};
    VkPipelineColorBlendStateCreateInfo cb = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
                                              .attachmentCount = 1, .pAttachments = &at};
    static const VkDynamicState dyn[] = {
        VK_DYNAMIC_STATE_VIEWPORT_WITH_COUNT, VK_DYNAMIC_STATE_SCISSOR_WITH_COUNT, VK_DYNAMIC_STATE_CULL_MODE,
        VK_DYNAMIC_STATE_FRONT_FACE, VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY, VK_DYNAMIC_STATE_PRIMITIVE_RESTART_ENABLE,
        VK_DYNAMIC_STATE_VERTEX_INPUT_BINDING_STRIDE};
    VkPipelineDynamicStateCreateInfo dy = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
                                           .dynamicStateCount = sizeof dyn / sizeof *dyn, .pDynamicStates = dyn};
    const VkFormat out = VK_FORMAT_R16G16_SFLOAT;
    VkPipelineRenderingCreateInfo ri = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .colorAttachmentCount = 1,
                                        .pColorAttachmentFormats = &out};
    VkGraphicsPipelineCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &ri, .stageCount = 2,
                                       .pStages = st, .pVertexInputState = &vi, .pInputAssemblyState = &ia,
                                       .pViewportState = &vp, .pRasterizationState = &rs, .pMultisampleState = &ms,
                                       .pColorBlendState = &cb, .pDynamicState = &dy, .layout = P.pl};
    if (vkCreateGraphicsPipelines(vk_ctx()->device, VK_NULL_HANDLE, 1, &ci, NULL, &o->pipe) != VK_SUCCESS) o->pipe = VK_NULL_HANDLE;
    rt_log("inputs: motion of objects: pipeline for vertex formats %d %d %d%s in %.1f ms", (int)fmt[0], (int)fmt[1], (int)fmt[2],
           o->pipe ? "" : " failed", (double)(kern_now_ns() - t0) / 1e6);
    return o->pipe;
}

// The view-projections and both frames' matrices, for the shaders.
static VkDescriptorBufferInfo upload(VkExec *ex, const VkObjectMotionPass *p) {
    VkDescriptorBufferInfo o;
    size_t nn = (size_t)now->nrow * 16, nb = (size_t)before->nrow * 16;
    o.range = HEAD_ROWS * 16 + nn + nb;
    uint8_t *at = vk_exec_scratch(ex, o.range, &o.buffer, &o.offset);
    float h[HEAD_ROWS][4];
    for (int i = 0; i < 16; i++) h[i / 4][i % 4] = (float)p->vp[i], h[4 + i / 4][i % 4] = (float)p->last_vp[i];
    h[8][0] = (float)p->w, h[8][1] = (float)p->h, h[8][2] = p->near_z, h[8][3] = p->far_z;
    h[9][0] = p->jitter[0], h[9][1] = p->jitter[1], h[9][2] = h[9][3] = 0;
    memcpy(at, h, sizeof h);
    memcpy(at + sizeof h, now->m, nn);
    memcpy(at + sizeof h + nn, before->m, nb);
    return o;
}

static void begin(VkExec *ex, const VkObjectMotionPass *p, const VkDescriptorBufferInfo *rows, VkPipeline first) {
    VkCommandBuffer cb = ex->cb;
    VkMemoryBarrier2 mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, .srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                           .srcAccessMask = VK_ACCESS_2_SHADER_WRITE_BIT,
                           .dstStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                           .dstAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT};
    VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &mb};
    vkCmdPipelineBarrier2(cb, &di);
    VkRenderingAttachmentInfo at = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = p->motion,
                                    .imageLayout = VK_IMAGE_LAYOUT_GENERAL, .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD,
                                    .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
    VkRenderingInfo ri = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, {p->w, p->h}}, .layerCount = 1,
                          .colorAttachmentCount = 1, .pColorAttachments = &at};
    vkCmdBeginRendering(cb, &ri);
    // y as the replay's own viewports, moved as the scene's draws were
    VkViewport vp = {p->jitter[0], (float)p->h + p->jitter[1], (float)p->w, -(float)p->h, 0, 1};
    vkCmdSetViewportWithCount(cb, 1, &vp);
    vkCmdSetScissorWithCount(cb, 1, &ri.renderArea);
    // The pipeline before the descriptors: AMD's driver loses what is pushed while a pipeline of the game, with another
    // layout, is still bound. The shader then reads zeros and every mesh falls on one point.
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, first);
    VkDescriptorImageInfo ii = {p->nearest, p->depth, VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet w[2] = {
        {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = 0, .descriptorCount = 1,
         .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = rows},
        {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = 1, .descriptorCount = 1,
         .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &ii}};
    rec_push(vk_pipeline_push_fn(), cb, VK_PIPELINE_BIND_POINT_GRAPHICS, P.pl, 0, 2, w);
    ex->recorded++;
}

void vk_object_motion_record(VkExec *ex, uint64_t frame, const VkObjectMotionPass *p, int draw) {
    if (now->frame != frame || now->fence != ex->fence) return;   // nothing noted, or its buffers may be gone
    uint64_t t0 = timed(frame) ? kern_now_ns() : 0;
    int open = 0, last = -1;
    VkPipeline bound = VK_NULL_HANDLE;
    VkDescriptorBufferInfo rows;
    draw = draw && before->frame + 1 == frame && now->n && init();
    if (draw) find_all();
    for (int i = 0; i < now->n && draw; i++) {
        const Mesh *m = &now->mesh[i], *o = moved_from(m);
        if (!o) continue;
        VkPipeline pipe = pipe_for(m->fmt);
        if (!pipe) continue;
        if (!open) rows = upload(ex, p), begin(ex, p, &rows, bound = pipe), open = 1;
        if (pipe != bound) vkCmdBindPipeline(ex->cb, VK_PIPELINE_BIND_POINT_GRAPHICS, bound = pipe);
        const Mesh *l = last < 0 ? NULL : &now->mesh[last];
        if (!l || l->cull != m->cull) vkCmdSetCullMode(ex->cb, (VkCullModeFlags)m->cull);   // NVN_FACE_* are Vulkan's bits
        if (!l || l->cw != m->cw) vkCmdSetFrontFace(ex->cb, m->cw ? VK_FRONT_FACE_CLOCKWISE : VK_FRONT_FACE_COUNTER_CLOCKWISE);
        if (!l || l->topo != m->topo) vkCmdSetPrimitiveTopology(ex->cb, m->topo);
        if (!l || l->restart != m->restart) vkCmdSetPrimitiveRestartEnable(ex->cb, m->restart);
        VkBuffer vb[3];
        VkDeviceSize off[3], size[3], stride[3];
        for (int k = 0; k < 3; k++) {
            const Stream *s = &m->s[k];
            vb[k] = s->buf ? s->buf : rows.buffer, off[k] = s->buf ? s->off : rows.offset;   // unread: any bytes will do
            size[k] = s->buf ? s->size : 16, stride[k] = s->buf ? s->stride : 0;
        }
        vkCmdBindVertexBuffers2(ex->cb, 0, 3, vb, off, size, stride);
        const uint32_t pc[4] = {HEAD_ROWS + m->at, HEAD_ROWS + (uint32_t)now->nrow + o->at, m->rows, m->bones};
        vkCmdPushConstants(ex->cb, P.pl, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof pc, pc);
        vkCmdBindIndexBuffer(ex->cb, m->ib, m->ib_off, m->ib_type);
        vkCmdDrawIndexed(ex->cb, m->count, 1, 0, m->base, 0);
        ex->recorded++;
        last = i;
        T.moved++;
    }
    if (open) vkCmdEndRendering(ex->cb);
    T.frames++, T.noted += (uint64_t)now->n;
    if (t0) T.ns += kern_now_ns() - t0, T.timed++;
    if (T.frames == 1800) {
        rt_log("inputs: motion of objects, per frame over 1800: %.1f meshes noted, %.1f moved, %.1f not there a frame ago, "
               "%.3f ms of the replay thread", T.noted / 1800.0, T.moved / 1800.0, T.lost / 1800.0,
               T.timed ? (double)T.ns / 1e6 / (double)T.timed : 0.0);
        memset(&T, 0, sizeof T);
    }
}

void vk_object_motion_release(void) {
    VkCtx *c = vk_ctx();
    for (int i = 0; c && i < P.npipe; i++)
        if (P.pipe[i].pipe) vkDestroyPipeline(c->device, P.pipe[i].pipe, NULL);
    if (c && P.vs) vkDestroyShaderModule(c->device, P.vs, NULL);
    if (c && P.fs) vkDestroyShaderModule(c->device, P.fs, NULL);
    if (c && P.pl) vkDestroyPipelineLayout(c->device, P.pl, NULL);
    if (c && P.dsl) vkDestroyDescriptorSetLayout(c->device, P.dsl, NULL);
    memset(&P, 0, sizeof P);
    P.ok = -1;
    for (int i = 0; i < 2; i++) free(frames[i].mesh), free(frames[i].m);
    memset(frames, 0, sizeof frames);
}
