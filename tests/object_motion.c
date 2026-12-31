// The motion of single objects (runtime/vk_object_motion.c) on a device of its own and without game files: boxes that move
// between two frames go in as the game's draws would, and every vector is compared with the one a small renderer on the CPU
// finds. Boxes that stand still, or were put somewhere else, must keep what the camera's pass wrote.
// Built and run by object_motion_test.py. Returns 77 without a discrete GPU.
#define VK_REC_IMPL   // the plain vkCmd* calls: there is no recorder thread here (vk_rec.h)
#include <stdint.h>
#include <vulkan/vulkan.h>
static VkPipeline bound_pipe;   // since the pass began
static int early;               // descriptors pushed before the pass bound a pipeline of its own: lost on AMD in the game
static void bind_noted(VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipeline p) { bound_pipe = p, vkCmdBindPipeline(cb, bp, p); }
#define vkCmdBindPipeline bind_noted
#include "vk_object_motion.c"

#include <stdarg.h>
#include <stdio.h>

#define CK(e) do { VkResult r_ = (e); if (r_ != VK_SUCCESS) { printf("FAIL %s:%d %s = %d\n", __FILE__, __LINE__, #e, r_); exit(1); } } while (0)
enum { W = 640, H = 360, ARENA = 1 << 20 };
#define KEPT 123.0f   // what the motion image holds before the pass

// ---- What vk_object_motion.c takes from the runtime
static VkCtx ctx;
static uint8_t arena[2 * ARENA];   // uniform blocks; the second half is the copy the CPU may read, the first is poisoned
struct GfxShader { uint64_t fnv; int bones; };
void rt_log(const char *fmt, ...) { va_list a; va_start(a, fmt); vprintf(fmt, a); va_end(a); putchar('\n'); }
void rt_fatal(const char *fmt, ...) { va_list a; va_start(a, fmt); vprintf(fmt, a); va_end(a); exit(1); }
uint64_t kern_now_ns(void) { return 1; }
VkCtx *vk_ctx(void) { return &ctx; }
uint64_t gfx_shader_spirv_fnv(const GfxShader *s) { return s->fnv; }
uint32_t gfx_shader_inputs(const GfxShader *s, GfxShaderIo io[32]) { (void)io; return s->bones > 1 ? 0x51 : s->bones ? 0x41 : 1; }
uint32_t vk_pipeline_input_components(const GfxShader *s, uint32_t l) { (void)l; return (1u << s->bones) - 1; }
int gfx_shader_resources(const GfxShader *s, int kind, const GfxShaderRes **res) {
    static const GfxShaderRes r[3] = {{.slot = 3}, {.slot = 4}, {.slot = 5}};
    *res = r;
    return kind != GFX_RES_UBO ? 0 : s->bones ? 3 : 2;
}
VkPrimitiveTopology vk_pipeline_topology(int prim) { (void)prim; return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST; }
VkFormat vk_vertex_format(int f, int *type) {
    *type = f == 2 ? GFX_TYPE_UINT : GFX_TYPE_FLOAT;
    return f == 1 ? VK_FORMAT_R32G32B32_SFLOAT : f == 2 ? VK_FORMAT_R8G8B8A8_UINT : VK_FORMAT_R8G8B8A8_UNORM;
}
const void *vk_exec_ubo_bytes(const VkExec *ex, int st, int slot, uint32_t read, uint64_t *n, int *src) {
    (void)read;
    const p_bind_buf *b = &ex->ubo[st][slot - 3];
    *n = b->size, *src = VK_EXEC_UB_SNAP;
    return (const void *)(uintptr_t)b->addr;
}
const void *vk_usnap_cpu_bytes(const void *p, uint64_t n) { (void)n; return (const uint8_t *)p + ARENA; }
PFN_vkCmdPushDescriptorSetKHR vk_pipeline_push_fn(void) {
    return (PFN_vkCmdPushDescriptorSetKHR)vkGetDeviceProcAddr(ctx.device, "vkCmdPushDescriptorSetKHR");
}
void rec_push(PFN_vkCmdPushDescriptorSetKHR fn, VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipelineLayout layout, uint32_t set,
              uint32_t n, const VkWriteDescriptorSet *w) {
    if (!bound_pipe) early++;
    fn(cb, bp, layout, set, n, w);
}

// ---- The device
static VkQueue queue;
static uint32_t fam;
static VkPhysicalDeviceMemoryProperties mp;
static int n_errors, failures;
static PFN_vkCmdSetVertexInputEXT set_layout;   // NULL: the device has no dynamic vertex layouts

static VkBool32 VKAPI_CALL on_message(VkDebugUtilsMessageSeverityFlagBitsEXT s, VkDebugUtilsMessageTypeFlagsEXT t,
                                      const VkDebugUtilsMessengerCallbackDataEXT *d, void *u) {
    (void)s, (void)t, (void)u;
    if (n_errors++ < 20) printf("VALIDATION %s: %.400s\n", d->pMessageIdName ? d->pMessageIdName : "", d->pMessage);
    return 0;
}

static int make_device(int validation) {
    const char *layer = "VK_LAYER_KHRONOS_validation", *iext = VK_EXT_DEBUG_UTILS_EXTENSION_NAME;
    VkApplicationInfo ai = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_3};
    VkInstanceCreateInfo ii = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &ai,
                               .enabledLayerCount = (uint32_t)validation, .ppEnabledLayerNames = &layer,
                               .enabledExtensionCount = (uint32_t)validation, .ppEnabledExtensionNames = &iext};
    VkInstance inst;
    VkResult r = vkCreateInstance(&ii, NULL, &inst);
    if (r != VK_SUCCESS && validation) {
        printf("no validation layer here: without it\n");
        validation = 0, ii.enabledLayerCount = ii.enabledExtensionCount = 0;
        r = vkCreateInstance(&ii, NULL, &inst);
    }
    CK(r);
    if (validation) {
        VkDebugUtilsMessengerCreateInfoEXT mi = {.sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT,
            .messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT,
            .messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT, .pfnUserCallback = on_message};
        VkDebugUtilsMessengerEXT m;
        CK(((PFN_vkCreateDebugUtilsMessengerEXT)vkGetInstanceProcAddr(inst, "vkCreateDebugUtilsMessengerEXT"))(inst, &mi, NULL, &m));
    }
    VkPhysicalDevice pd[8];
    uint32_t n = 8;
    vkEnumeratePhysicalDevices(inst, &n, pd);
    VkPhysicalDeviceProperties p;
    for (uint32_t i = 0; i < n && !ctx.phys; i++) {
        vkGetPhysicalDeviceProperties(pd[i], &p);
        if (p.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) ctx.phys = pd[i];
    }
    if (!ctx.phys) return 0;
    printf("gpu: %s\n", p.deviceName);
    vkGetPhysicalDeviceMemoryProperties(ctx.phys, &mp);
    VkQueueFamilyProperties qf[16];
    n = 16;
    vkGetPhysicalDeviceQueueFamilyProperties(ctx.phys, &n, qf);
    for (fam = 0; fam < n; fam++)
        if ((qf[fam].queueFlags & 3) == 3) break;
    VkPhysicalDeviceVulkan13Features f13 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, .synchronization2 = 1,
                                            .dynamicRendering = 1};
    float one = 1;
    const char *ext[2] = {VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME, VK_EXT_VERTEX_INPUT_DYNAMIC_STATE_EXTENSION_NAME};
    static VkExtensionProperties ep[1024];
    uint32_t ne = 1024, dynamic = 0;
    vkEnumerateDeviceExtensionProperties(ctx.phys, NULL, &ne, ep);
    for (uint32_t i = 0; i < ne; i++) dynamic |= !strcmp(ep[i].extensionName, ext[1]);
    VkPhysicalDeviceVertexInputDynamicStateFeaturesEXT vf = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_INPUT_DYNAMIC_STATE_FEATURES_EXT, .vertexInputDynamicState = 1};
    if (dynamic) f13.pNext = &vf;
    VkDeviceQueueCreateInfo qi = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = fam, .queueCount = 1, .pQueuePriorities = &one};
    VkDeviceCreateInfo di = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pNext = &f13, .queueCreateInfoCount = 1, .pQueueCreateInfos = &qi,
                             .enabledExtensionCount = 1 + dynamic, .ppEnabledExtensionNames = ext,
                             .pEnabledFeatures = &(VkPhysicalDeviceFeatures){.robustBufferAccess = 1}};   // as the game's device
    CK(vkCreateDevice(ctx.phys, &di, NULL, &ctx.device));
    vkGetDeviceQueue(ctx.device, fam, 0, &queue);
    if (dynamic) set_layout = (PFN_vkCmdSetVertexInputEXT)vkGetDeviceProcAddr(ctx.device, "vkCmdSetVertexInputEXT");
    printf("dynamic vertex layouts: %s\n", set_layout ? "yes" : "no");
    return 1;
}

static uint32_t mem_type(uint32_t bits, VkMemoryPropertyFlags want) {
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++)
        if ((bits >> i & 1) && (mp.memoryTypes[i].propertyFlags & want) == want) return i;
    printf("FAIL no memory type\n");
    exit(1);
}

typedef struct { VkBuffer buf; uint8_t *map; } Buf;
static Buf make_buf(VkDeviceSize n) {
    Buf b;
    VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = n,
                             .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                                      VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT};
    CK(vkCreateBuffer(ctx.device, &bi, NULL, &b.buf));
    VkMemoryRequirements r;
    vkGetBufferMemoryRequirements(ctx.device, b.buf, &r);
    VkMemoryAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = r.size,
        .memoryTypeIndex = mem_type(r.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)};
    VkDeviceMemory m;
    CK(vkAllocateMemory(ctx.device, &ai, NULL, &m));
    CK(vkBindBufferMemory(ctx.device, b.buf, m, 0));
    CK(vkMapMemory(ctx.device, m, 0, VK_WHOLE_SIZE, 0, (void **)&b.map));
    return b;
}
static Buf scratch_buf;
static VkDeviceSize scratch_at;
uint8_t *vk_exec_scratch(VkExec *ex, uint64_t size, VkBuffer *buf, VkDeviceSize *off) {
    (void)ex;
    *buf = scratch_buf.buf, *off = scratch_at;
    scratch_at += (size + 255) & ~255ull;
    return scratch_buf.map + *off;
}

typedef struct { VkImage img; VkImageView view; Buf buf; } Img;
static Img make_img(VkFormat fmt, VkImageUsageFlags use) {
    Img i = {.buf = make_buf(W * H * 4)};   // both formats have 4 bytes
    VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = fmt, .extent = {W, H, 1},
                            .mipLevels = 1, .arrayLayers = 1, .samples = 1,
                            .usage = use | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT};
    CK(vkCreateImage(ctx.device, &ci, NULL, &i.img));
    VkMemoryRequirements r;
    vkGetImageMemoryRequirements(ctx.device, i.img, &r);
    VkMemoryAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = r.size,
                               .memoryTypeIndex = mem_type(r.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)};
    VkDeviceMemory m;
    CK(vkAllocateMemory(ctx.device, &ai, NULL, &m));
    CK(vkBindImageMemory(ctx.device, i.img, m, 0));
    VkImageViewCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = i.img, .viewType = VK_IMAGE_VIEW_TYPE_2D,
                                .format = fmt, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    CK(vkCreateImageView(ctx.device, &vi, NULL, &i.view));
    return i;
}

static void full_barrier(VkCommandBuffer cb, const Img *fresh) {
    VkImageMemoryBarrier2 im = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2, .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                                .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                                .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT,
                                .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                                .image = fresh ? fresh->img : VK_NULL_HANDLE, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    VkMemoryBarrier2 mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                           .srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT, .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                           .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT};
    VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &mb,
                           .imageMemoryBarrierCount = fresh != NULL, .pImageMemoryBarriers = &im};
    vkCmdPipelineBarrier2(cb, &di);
}

// The game's draws before the pass: pipelines that take the vertex layout as dynamic state (vk_pipeline.c), here one whose
// triangles are all culled. What they leave behind must not reach the pass.
static void game_draw(VkCommandBuffer cb, VkImageView view, VkBuffer vb, VkBuffer rows) {
    static VkPipeline pipe;
    static VkPipelineLayout pl;   // not the pass's: other bindings and other push constants
    if (!set_layout || !init()) return;
    if (!pipe) {
        VkDescriptorSetLayoutBinding db[4];
        for (uint32_t i = 0; i < 4; i++)
            db[i] = (VkDescriptorSetLayoutBinding){i, i ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1,
                                                   VK_SHADER_STAGE_ALL_GRAPHICS, NULL};
        VkDescriptorSetLayoutCreateInfo dc = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
                                              .flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR, .bindingCount = 4, .pBindings = db};
        VkDescriptorSetLayout dl;
        CK(vkCreateDescriptorSetLayout(ctx.device, &dc, NULL, &dl));
        VkPushConstantRange pr = {VK_SHADER_STAGE_ALL_GRAPHICS, 0, 64};
        VkPipelineLayoutCreateInfo lc = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &dl,
                                         .pushConstantRangeCount = 1, .pPushConstantRanges = &pr};
        CK(vkCreatePipelineLayout(ctx.device, &lc, NULL, &pl));
        VkPipelineShaderStageCreateInfo st = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                                              .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = P.vs, .pName = "main"};
        VkPipelineInputAssemblyStateCreateInfo ia = {.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
                                                     .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
        VkViewport v = {0, 0, W, H, 0, 1};
        VkRect2D sc = {{0, 0}, {W, H}};
        VkPipelineViewportStateCreateInfo vp = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1,
                                                .pViewports = &v, .scissorCount = 1, .pScissors = &sc};
        VkPipelineRasterizationStateCreateInfo rs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
                                                     .cullMode = VK_CULL_MODE_FRONT_AND_BACK, .lineWidth = 1.0f};
        VkPipelineMultisampleStateCreateInfo ms = {.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
                                                   .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
        VkPipelineColorBlendAttachmentState at = {0};
        VkPipelineColorBlendStateCreateInfo bl = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
                                                  .attachmentCount = 1, .pAttachments = &at};
        VkDynamicState dyn = VK_DYNAMIC_STATE_VERTEX_INPUT_EXT;
        VkPipelineDynamicStateCreateInfo dy = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
                                               .dynamicStateCount = 1, .pDynamicStates = &dyn};
        const VkFormat out = VK_FORMAT_R16G16_SFLOAT;
        VkPipelineRenderingCreateInfo ri = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .colorAttachmentCount = 1,
                                            .pColorAttachmentFormats = &out};
        VkGraphicsPipelineCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &ri, .stageCount = 1,
                                           .pStages = &st, .pInputAssemblyState = &ia, .pViewportState = &vp, .pRasterizationState = &rs,
                                           .pMultisampleState = &ms, .pColorBlendState = &bl, .pDynamicState = &dy, .layout = pl};
        CK(vkCreateGraphicsPipelines(ctx.device, VK_NULL_HANDLE, 1, &ci, NULL, &pipe));
    }
    VkRenderingAttachmentInfo at = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = view,
                                    .imageLayout = VK_IMAGE_LAYOUT_GENERAL, .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD,
                                    .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
    VkRenderingInfo ri = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, {W, H}}, .layerCount = 1,
                          .colorAttachmentCount = 1, .pColorAttachments = &at};
    vkCmdBeginRendering(cb, &ri);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
    VkVertexInputBindingDescription2EXT b = {.sType = VK_STRUCTURE_TYPE_VERTEX_INPUT_BINDING_DESCRIPTION_2_EXT, .binding = 5, .divisor = 1};
    VkVertexInputAttributeDescription2EXT a[3];
    const VkFormat f[3] = {VK_FORMAT_R32_SFLOAT, VK_FORMAT_R32_UINT, VK_FORMAT_R32_SFLOAT};
    for (uint32_t i = 0; i < 3; i++)
        a[i] = (VkVertexInputAttributeDescription2EXT){.sType = VK_STRUCTURE_TYPE_VERTEX_INPUT_ATTRIBUTE_DESCRIPTION_2_EXT,
                                                       .location = i, .binding = 5, .format = f[i]};
    set_layout(cb, 1, &b, 3, a);
    VkDeviceSize zero = 0;
    vkCmdBindVertexBuffers(cb, 5, 1, &vb, &zero);
    VkDescriptorBufferInfo bi = {rows, 0, VK_WHOLE_SIZE};
    VkWriteDescriptorSet w = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .descriptorCount = 1,
                              .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &bi};
    rec_push(vk_pipeline_push_fn(), cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pl, 0, 1, &w);
    const uint32_t pc[16] = {HEAD_ROWS, HEAD_ROWS, 3, 0};
    vkCmdPushConstants(cb, pl, VK_SHADER_STAGE_ALL_GRAPHICS, 0, sizeof pc, pc);
    vkCmdDraw(cb, 3, 1, 0, 0);
    vkCmdEndRendering(cb);
}

// ---- The scene: boxes in front of a camera that moves as well
typedef struct { float pad; float pos[3]; uint8_t bone[4], weight[4]; uint32_t pad2; } Vtx;
typedef struct { double m[2][3][12]; } Place;   // per frame, per bone: 3x4, mesh to world
typedef struct { const char *name; int shader, box, jumps, still, fresh; Place p; } Thing;
enum { VERTS = 8, IDX = 36, BOXES = 3 };
static const GfxShader shaders[3] = {{0x1111, 0}, {0x2222, 2}, {0x3333, 1}};
static Vtx verts[BOXES * VERTS];
static uint16_t idx[IDX];

static void put(double m[12], double angle, double x, double y, double z) {   // a turn about y and a place
    double c = cos(angle), s = sin(angle);
    const double r[12] = {c, 0, s, x, 0, 1, 0, y, -s, 0, c, z};
    memcpy(m, r, sizeof r);
}

static void view_proj(double vp[16], double x, double y, double angle) {   // the game's: rows, depth from -w to w, looking along -z
    const double n = 0.2, f = 2000, g = 1 / tan(0.48), c = cos(angle), s = sin(angle);
    const double v[16] = {c, 0, -s, -(c * x), 0, 1, 0, -y, s, 0, c, -(s * x), 0, 0, 0, 1};
    const double p[16] = {g * H / W, 0, 0, 0, 0, g, 0, 0, 0, 0, -(f + n) / (f - n), -2 * f * n / (f - n), 0, 0, -1, 0};
    for (int r = 0; r < 4; r++)
        for (int k = 0; k < 4; k++) {
            vp[r * 4 + k] = 0;
            for (int i = 0; i < 4; i++) vp[r * 4 + k] += p[r * 4 + i] * v[i * 4 + k];
        }
}

static void clip_of(const Thing *t, const double vp[16], int frame, const Vtx *v, double o[4]) {
    double w[4] = {0, 0, 0, 1};
    int bones = shaders[t->shader].bones;
    for (int b = 0; b < (bones ? bones : 1); b++) {
        const double *m = t->p.m[frame][bones ? v->bone[b] : 0], k = bones > 1 ? v->weight[b] / 255.0 : 1;
        for (int r = 0; r < 3; r++) w[r] += k * (m[r * 4] * v->pos[0] + m[r * 4 + 1] * v->pos[1] + m[r * 4 + 2] * v->pos[2] + m[r * 4 + 3]);
    }
    for (int r = 0; r < 4; r++) o[r] = vp[r * 4] * w[0] + vp[r * 4 + 1] * w[1] + vp[r * 4 + 2] * w[2] + vp[r * 4 + 3];
}

static float want_depth[W * H], want[W * H][2];
static int who[W * H];

// The nearest surface of every pixel, its depth and where it was a frame ago.
static float jitter[2];   // what an upscaler moves the scene by in this frame; no part of the motion

static void draw_on_cpu(const Thing *t, int id, const double vp[2][16]) {
    for (int i = 0; i < IDX; i += 3) {
        double c[3][4], q[3][4], x[3], y[3];
        for (int k = 0; k < 3; k++) {
            const Vtx *v = &verts[t->box * VERTS + idx[i + k]];
            clip_of(t, vp[1], 1, v, c[k]), clip_of(t, vp[0], 0, v, q[k]);
            x[k] = (c[k][0] / c[k][3] + 1) * W / 2 + jitter[0], y[k] = (1 - c[k][1] / c[k][3]) * H / 2 + jitter[1];
        }
        double area = (x[1] - x[0]) * (y[2] - y[0]) - (x[2] - x[0]) * (y[1] - y[0]);
        if (area >= 0) continue;   // y down: seen from behind
        for (int py = 0; py < H; py++)
            for (int px = 0; px < W; px++) {
                double b[3], X = px + 0.5, Y = py + 0.5, iw = 0, z = 0, l[4] = {0};
                for (int k = 0; k < 3; k++) {
                    int m = (k + 1) % 3, n = (k + 2) % 3;
                    b[k] = ((x[m] - X) * (y[n] - Y) - (x[n] - X) * (y[m] - Y)) / area;
                }
                if (b[0] < 0 || b[1] < 0 || b[2] < 0) continue;
                for (int k = 0; k < 3; k++) iw += b[k] / c[k][3], z += b[k] * c[k][2] / c[k][3];
                for (int k = 0; k < 3; k++)
                    for (int r = 0; r < 4; r++) l[r] += b[k] / c[k][3] / iw * q[k][r];
                float d = (float)(z * 0.5 + 0.5);
                int at = py * W + px;
                if (d >= want_depth[at]) continue;
                want_depth[at] = d, who[at] = id;
                want[at][0] = (float)((l[0] / l[3] + 1) * W / 2 - (X - jitter[0]));
                want[at][1] = (float)((1 - l[1] / l[3]) * H / 2 - (Y - jitter[1]));
            }
    }
}

static float half(uint16_t h) {
    int e = h >> 10 & 31, m = h & 1023;
    float v = e ? ldexpf((float)(m + 1024), e - 25) : ldexpf((float)m, -24);
    return h >> 15 ? -v : v;
}

int main(int argc, char **argv) {
    int validation = 1;
    for (int i = 1; i < argc; i++)
        if (!strcmp(argv[i], "--no-validation")) validation = 0;
        else if (!strcmp(argv[i], "--jitter")) jitter[0] = 0.4375f, jitter[1] = -0.3125f;
    if (!make_device(validation)) return printf("SKIP: no discrete GPU\n"), 77;

    for (int b = 0; b < BOXES; b++)
        for (int i = 0; i < VERTS; i++) {
            Vtx *v = &verts[b * VERTS + i];
            const float half_w = b == 2 ? 0.5f : 1.0f;
            v->pos[0] = i & 1 ? half_w : -half_w, v->pos[1] = i & 2 ? 1.0f : -1.0f, v->pos[2] = i & 4 ? half_w : -half_w;
            v->pad = 1e30f, v->pad2 = ~0u;
            int up = i >> 1 & 1;   // the upper corners follow the second bone more
            v->bone[0] = 0, v->bone[1] = 1, v->bone[2] = v->bone[3] = 200;
            v->weight[0] = up ? 51 : 204, v->weight[1] = (uint8_t)(255 - v->weight[0]);
        }
    static const uint8_t quad[6][4] = {{4, 5, 7, 6}, {1, 0, 2, 3}, {5, 1, 3, 7}, {0, 4, 6, 2}, {6, 7, 3, 2}, {0, 1, 5, 4}};   // outward
    for (int f = 0; f < 6; f++) {
        static const uint8_t t[6] = {0, 1, 2, 0, 2, 3};
        for (int k = 0; k < 6; k++) idx[f * 6 + k] = quad[f][t[k]];
    }
    enum { RIGID, SKINNED, STANDS, TWIN_A, TWIN_B, JUMPED, BEHIND, ONE_BONE, FRESH, REBORN, N };
    Thing th[N] = {[RIGID] = {"rigid", 0, 0, 0, 0, 0, {{{{0}}}}}, [SKINNED] = {"skinned", 1, 1, 0, 0, 0, {{{{0}}}}},
                   [STANDS] = {"still", 0, 2, 0, 1, 0, {{{{0}}}}}, [TWIN_A] = {"twin a", 0, 2, 0, 0, 0, {{{{0}}}}},
                   [TWIN_B] = {"twin b", 0, 2, 0, 0, 0, {{{{0}}}}}, [JUMPED] = {"put elsewhere", 0, 1, 1, 0, 0, {{{{0}}}}},
                   [BEHIND] = {"half hidden", 2, 2, 0, 0, 0, {{{{0}}}}}, [ONE_BONE] = {"one bone", 2, 0, 0, 0, 0, {{{{0}}}}},
                   [FRESH] = {"new copy", 0, 2, 0, 0, 1, {{{{0}}}}}, [REBORN] = {"skinned, reborn", 1, 1, 1, 0, 0, {{{{0}}}}}};
    for (int f = 0; f < 2; f++) {
        double d = f;
        put(th[RIGID].p.m[f][0], 0.4 + 0.1 * d, -4 + 0.3 * d, 0.5 + 0.2 * d, -12);
        put(th[SKINNED].p.m[f][0], 0.2, 0, 0, -10), put(th[SKINNED].p.m[f][1], 0.2 + 0.2 * d, 0.4 * d, 0.1 * d, -10);
        put(th[STANDS].p.m[f][0], 0.3, 4, 2, -14);
        put(th[TWIN_A].p.m[f][0], 0.1, 3 + 0.1 * d, -1.5, -9), put(th[TWIN_B].p.m[f][0], 0.1, 5 - 0.1 * d, -1.5, -11);
        put(th[JUMPED].p.m[f][0], 0, -3 + 9 * d, 4 - 1.0 * d, -20);
        put(th[BEHIND].p.m[f][0], 0, -4.5 + 0.2 * d, 1.5, -16);
        put(th[FRESH].p.m[f][0], 0.1, 6.2, -1.5, -11);   // beside twin b, and only there in the second frame
        for (int b = 0; b < 2; b++) put(th[REBORN].p.m[f][b], 0, -9 + 6 * d, 3.5 - 6.5 * d + 0.1 * b, -18);   // its third bone stays: unused
        put(th[ONE_BONE].p.m[f][0], 0.5 - 0.1 * d, -2 + 0.1 * d, -3, -15);
    }
    double vp[2][16];
    view_proj(vp[0], 0, 0, 0), view_proj(vp[1], 0.15, 0.05, 0.01);

    enum { VOFF = 512, IOFF = 128, BASE = 3 };
    Buf vb = make_buf(VOFF + sizeof verts + BASE * sizeof(Vtx)), ib = make_buf(IOFF + sizeof idx);
    memset(vb.map, 0xff, VOFF), memcpy(vb.map + VOFF, verts, sizeof verts), memcpy(ib.map + IOFF, idx, sizeof idx);
    scratch_buf = make_buf(1 << 20);
    Img motion = make_img(VK_FORMAT_R16G16_SFLOAT, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT);
    Img depth = make_img(VK_FORMAT_R32_SFLOAT, VK_IMAGE_USAGE_SAMPLED_BIT);
    VkSamplerCreateInfo si = {.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    VkSampler nearest;
    CK(vkCreateSampler(ctx.device, &si, NULL, &nearest));
    for (int i = 0; i < W * H; i++) want_depth[i] = 1, who[i] = -1;
    for (int i = 0; i < N; i++) draw_on_cpu(&th[i], i, (const double (*)[16])vp);
    memcpy(depth.buf.map, want_depth, sizeof want_depth);

    VkCommandPoolCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .queueFamilyIndex = fam};
    VkCommandPool pool;
    CK(vkCreateCommandPool(ctx.device, &pi, NULL, &pool));
    static VkExec ex;
    size_t used = 0;
    for (int f = 0; f < 2; f++) {
        VkCommandBufferAllocateInfo ca = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = pool, .commandBufferCount = 1};
        CK(vkAllocateCommandBuffers(ctx.device, &ca, &ex.cb));
        VkCommandBufferBeginInfo bi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        CK(vkBeginCommandBuffer(ex.cb, &bi));
        ex.fence = (uint64_t)f + 1;
        if (!f) {
            full_barrier(ex.cb, &motion), full_barrier(ex.cb, &depth);
            VkClearColorValue k = {.float32 = {KEPT, KEPT}};
            VkImageSubresourceRange rg = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            vkCmdClearColorImage(ex.cb, motion.img, VK_IMAGE_LAYOUT_GENERAL, &k, 1, &rg);
            VkBufferImageCopy r = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {W, H, 1}};
            vkCmdCopyBufferToImage(ex.cb, depth.buf.buf, depth.img, VK_IMAGE_LAYOUT_GENERAL, 1, &r);
            full_barrier(ex.cb, NULL);
        }
        for (int k = 0; k < N; k++) {
            int i = f && (k == TWIN_A || k == TWIN_B) ? TWIN_A + TWIN_B - k : k;   // the twins change places in the order
            const Thing *t = &th[i];
            if (t->fresh && !f) continue;
            int bones = shaders[t->shader].bones, bank = bones ? 5 : 4;
            uint64_t n = bones ? 3 * 48 : RIGID_BLOCK;
            float *m = (float *)(void *)(arena + ARENA + used);
            memset(arena + used, 0xff, n);
            for (int q = 0; q < (bones ? 36 : 12); q++) m[q] = (float)t->p.m[f][q / 12][q % 12];
            memset(ex.ubo, 0, sizeof ex.ubo);
            ex.ubo[0][bank - 3] = (p_bind_buf){.index = bank - 3, .addr = (uint64_t)(uintptr_t)(arena + used), .size = n};
            used += 512;
            ex.vbuf[0].address = 0x1000;
            VkPipeState s = {.vs = &shaders[t->shader], .poly = {.cull = 2, .front = NVN_FRONT_FACE_CCW, .mode = NVN_POLYGON_MODE_FILL}, .ds = {.dt = 1, .dw = 1}};
            const va_st va[3] = {{.fmt = 1, .offset = offsetof(Vtx, pos), .stream = 2}, {.fmt = 3, .offset = offsetof(Vtx, weight), .stream = 2},
                                 {.fmt = 2, .offset = offsetof(Vtx, bone), .stream = 2}};
            memcpy(&s.vattr[0], &va[0], 4), memcpy(&s.vattr[4], &va[1], 4), memcpy(&s.vattr[6], &va[2], 4);
            s.vstream[2].stride = sizeof(Vtx);
            VkBuffer b[16] = {[2] = vb.buf};
            // the base vertex takes back what the stream starts too early
            VkDeviceSize off[16] = {[2] = VOFF - BASE * sizeof(Vtx)}, size[16] = {[2] = (VERTS * BOXES + BASE) * sizeof(Vtx)};
            vk_object_motion_draw(&ex, (uint64_t)f + 7, &s, &(VkVertexSource){b, off, size, ib.buf, IOFF, VK_INDEX_TYPE_UINT16, 0x2000, IDX, 1,
                                  BASE + t->box * VERTS});
        }
        full_barrier(ex.cb, NULL);
        game_draw(ex.cb, motion.view, vb.buf, scratch_buf.buf);
        full_barrier(ex.cb, NULL);
        bound_pipe = VK_NULL_HANDLE;
        vk_object_motion_record(&ex, (uint64_t)f + 7, &(VkObjectMotionPass){motion.view, depth.view, nearest, W, H, 0.2f, 2000.0f, {jitter[0], jitter[1]}, vp[f], vp[0]}, f);
        if (f) {
            full_barrier(ex.cb, NULL);
            VkBufferImageCopy r = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {W, H, 1}};
            vkCmdCopyImageToBuffer(ex.cb, motion.img, VK_IMAGE_LAYOUT_GENERAL, motion.buf.buf, 1, &r);
            full_barrier(ex.cb, NULL);
        }
        CK(vkEndCommandBuffer(ex.cb));
        VkSubmitInfo su = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &ex.cb};
        CK(vkQueueSubmit(queue, 1, &su, VK_NULL_HANDLE));
        CK(vkQueueWaitIdle(queue));
    }

    const uint16_t *got = (const uint16_t *)(const void *)motion.buf.map;
    for (int i = -1; i < N; i++) {
        int px = 0, bad = 0, kept = i < 0 || th[i].still || th[i].jumps || th[i].fresh;
        double worst = 0, mean = 0;
        for (int k = 0; k < W * H; k++) {
            if (who[k] != i) continue;
            float x = half(got[k * 2]), y = half(got[k * 2 + 1]);
            double e = hypot(x - (kept ? KEPT : want[k][0]), y - (kept ? KEPT : want[k][1]));
            px++, mean += e;
            if (e > 0.1) bad++;
            else if (e > worst) worst = e;
        }
        // pixels cut by an edge may go either way
        int ok = px > 50 && bad <= px / 50;
        printf("%-4s %-15s %6d pixels, %d wrong, the others within %.3f px, mean error %.3f\n", ok ? "ok" : "FAIL", i < 0 ? "background" : th[i].name,
               px, bad, worst, px ? mean / px : 0);
        failures += !ok;
    }
    vkDeviceWaitIdle(ctx.device);
    vk_object_motion_release();
    if (early) printf("FAIL descriptors pushed before the pass bound its pipeline\n");
    if (n_errors) printf("FAIL %d validation errors\n", n_errors);
    return failures || early || n_errors ? 1 : 0;
}
