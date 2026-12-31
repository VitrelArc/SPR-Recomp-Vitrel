// What the tests of AMD's DLLs share (ffx_framegen.c, ffx_upscale.c): the few functions the tested runtime files call, a
// Vulkan device of their own with the validation layer, and images that can be filled and read. Included once, after the
// tested file.
#pragma once
#include <math.h>
#include <stdarg.h>
#include <stdlib.h>

#define CK(e) do { VkResult r_ = (e); if (r_ != VK_SUCCESS) { printf("FAIL %s:%d %s = %d\n", __FILE__, __LINE__, #e, r_); exit(1); } } while (0)

// ---- What the tested files take from the runtime
void rt_log(const char *fmt, ...) {
    va_list a;
    va_start(a, fmt);
    vprintf(fmt, a);
    va_end(a);
    putchar('\n');
}
double cfg_double(const char *name) { (void)name; return 1000; }   // TOTK_HDR_PEAK_NITS
void vk_queue_lock(void) {}
void vk_queue_unlock(void) {}
struct PlatThread { HANDLE h; PlatThreadFn fn; void *arg; };
static DWORD WINAPI thread_main(void *p) { PlatThread *t = p; t->fn(t->arg); return 0; }
PlatThread *plat_thread_new(PlatThreadFn fn, void *arg, const char *name) {
    (void)name;
    PlatThread *t = malloc(sizeof *t);
    *t = (PlatThread){.fn = fn, .arg = arg};
    t->h = CreateThread(NULL, 16u << 20, thread_main, t, STACK_SIZE_PARAM_IS_A_RESERVATION, NULL);
    return t;
}
void plat_thread_join(PlatThread *t) { WaitForSingleObject(t->h, INFINITE), CloseHandle(t->h), free(t); }
void plat_mutex_lock(PlatMutex *m) { (void)m; }   // the threads here take turns
void plat_mutex_unlock(PlatMutex *m) { (void)m; }
uint64_t plat_now_ns(void) {
    LARGE_INTEGER c, f;
    QueryPerformanceCounter(&c), QueryPerformanceFrequency(&f);
    return (uint64_t)((double)c.QuadPart * 1e9 / (double)f.QuadPart);
}

// ---- The device
static VkInstance inst;
static VkPhysicalDevice phys;
static VkDevice dev;
static VkQueue queue;
static uint32_t fam;
static VkPhysicalDeviceMemoryProperties mp;
static float ts_period;
static int no_validation, n_errors, n_shader_errors, failures;
static const char *spoil = "";   // --spoil: an input that is wrong on purpose

static VkBool32 VKAPI_CALL on_message(VkDebugUtilsMessageSeverityFlagBitsEXT s, VkDebugUtilsMessageTypeFlagsEXT t,
                                      const VkDebugUtilsMessengerCallbackDataEXT *d, void *u) {
    (void)s, (void)t, (void)u;
    const char *id = d->pMessageIdName ? d->pMessageIdName : "";
    // what the layer says about the code of AMD's shaders and the 16 and 64-bit types they declare for their own images:
    // counted, not a failure of ours
    static const char *const amd[] = {"Spirv", "VkShaderModuleCreateInfo", "PipelineShaderStageCreateInfo", "SampledType-04471", "None-02691",
                                     "OpImageWrite-08795"};
    for (size_t i = 0; i < sizeof amd / sizeof *amd; i++)
        if (strstr(id, amd[i])) return n_shader_errors++, 0;
    if (n_errors++ < 20) printf("VALIDATION %s: %.400s\n", id, d->pMessage);
    return 0;
}

static int has_ext(const char *name) {
    static VkExtensionProperties e[512];
    static uint32_t n;
    if (!n) n = 512, vkEnumerateDeviceExtensionProperties(phys, NULL, &n, e);
    for (uint32_t i = 0; i < n; i++)
        if (!strcmp(e[i].extensionName, name)) return 1;
    return 0;
}

// Graphics memory this process uses, by the driver's count, in MB; 0 without VK_EXT_memory_budget. AMD's own query leaves
// out most of what FSR 3 takes.
static double used_mb(void) {
    if (!has_ext(VK_EXT_MEMORY_BUDGET_EXTENSION_NAME)) return 0;
    VkPhysicalDeviceMemoryBudgetPropertiesEXT b = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT};
    VkPhysicalDeviceMemoryProperties2 p = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2, .pNext = &b};
    vkGetPhysicalDeviceMemoryProperties2(phys, &p);
    double sum = 0;
    for (uint32_t i = 0; i < p.memoryProperties.memoryHeapCount; i++)
        if (p.memoryProperties.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) sum += (double)b.heapUsage[i];
    return sum / 1048576.0;
}

// 0: no discrete GPU.
static int make_device(void) {
    const char *layer = "VK_LAYER_KHRONOS_validation", *iext = VK_EXT_DEBUG_UTILS_EXTENSION_NAME;
    VkApplicationInfo ai = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_3};
    VkInstanceCreateInfo ii = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &ai,
                               .enabledLayerCount = !no_validation, .ppEnabledLayerNames = &layer,
                               .enabledExtensionCount = !no_validation, .ppEnabledExtensionNames = &iext};
    VkResult r = vkCreateInstance(&ii, NULL, &inst);
    if (r != VK_SUCCESS && !no_validation) {
        printf("no validation layer here: without it\n");
        no_validation = 1, ii.enabledLayerCount = ii.enabledExtensionCount = 0;
        r = vkCreateInstance(&ii, NULL, &inst);
    }
    CK(r);
    if (!no_validation) {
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
    for (uint32_t i = 0; i < n && !phys; i++) {
        vkGetPhysicalDeviceProperties(pd[i], &p);
        if (p.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) phys = pd[i];
    }
    if (!phys) return 0;
    printf("gpu: %s\n", p.deviceName);
    ts_period = p.limits.timestampPeriod;
    vkGetPhysicalDeviceMemoryProperties(phys, &mp);
    VkQueueFamilyProperties qf[16];
    n = 16;
    vkGetPhysicalDeviceQueueFamilyProperties(phys, &n, qf);
    for (fam = 0; fam < n; fam++)
        if ((qf[fam].queueFlags & 3) == 3) break;
    // the features the runtime enables (vk_device.c create_device), as far as AMD's shaders care
    VkPhysicalDeviceCooperativeMatrixFeaturesKHR cm = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COOPERATIVE_MATRIX_FEATURES_KHR};
    VkPhysicalDeviceShaderFloat8FeaturesEXT f8 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT8_FEATURES_EXT};
    VkPhysicalDeviceShaderImageAtomicInt64FeaturesEXT i64 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_IMAGE_ATOMIC_INT64_FEATURES_EXT};
    VkPhysicalDeviceVulkan13Features f13 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    VkPhysicalDeviceVulkan12Features f12 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, .pNext = &f13};
    VkPhysicalDeviceVulkan11Features f11 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES, .pNext = &f12};
    VkPhysicalDeviceFeatures2 f2 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &f11};
    const char *ext[4];
    uint32_t ne = 0;
    void **tail = &f13.pNext;
    ext[ne++] = VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME;
    if (has_ext(VK_KHR_COOPERATIVE_MATRIX_EXTENSION_NAME)) ext[ne++] = VK_KHR_COOPERATIVE_MATRIX_EXTENSION_NAME, *tail = &cm, tail = &cm.pNext;
    if (has_ext(VK_EXT_SHADER_FLOAT8_EXTENSION_NAME)) ext[ne++] = VK_EXT_SHADER_FLOAT8_EXTENSION_NAME, *tail = &f8, tail = &f8.pNext;
    if (has_ext(VK_EXT_SHADER_IMAGE_ATOMIC_INT64_EXTENSION_NAME)) ext[ne++] = VK_EXT_SHADER_IMAGE_ATOMIC_INT64_EXTENSION_NAME, *tail = &i64;
    vkGetPhysicalDeviceFeatures2(phys, &f2);
    float one = 1;
    VkDeviceQueueCreateInfo qi = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = fam, .queueCount = 1, .pQueuePriorities = &one};
    VkDeviceCreateInfo di = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pNext = &f2, .queueCreateInfoCount = 1, .pQueueCreateInfos = &qi,
                             .enabledExtensionCount = ne, .ppEnabledExtensionNames = ext};
    CK(vkCreateDevice(phys, &di, NULL, &dev));
    vkGetDeviceQueue(dev, fam, 0, &queue);
    return 1;
}

static uint32_t mem_type(uint32_t bits, VkMemoryPropertyFlags want) {
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++)
        if ((bits >> i & 1) && (mp.memoryTypes[i].propertyFlags & want) == want) return i;
    printf("FAIL no memory type\n");
    exit(1);
}

// An image with a mapped buffer of the same size to fill it from or read it into.
typedef struct {
    VkImage img;
    VkDeviceMemory mem, bmem;
    VkBuffer buf;
    uint8_t *map;
    uint32_t w, h;
} Img;

static Img make_img(VkFormat fmt, uint32_t w, uint32_t h, int storage) {
    Img i = {.w = w, .h = h};
    const uint32_t bytes = fmt == VK_FORMAT_R16G16B16A16_SFLOAT ? 8 : 4;
    VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = fmt, .extent = {w, h, 1},
                            .mipLevels = 1, .arrayLayers = 1, .samples = 1,
                            .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                                     (storage ? VK_IMAGE_USAGE_STORAGE_BIT : 0)};
    CK(vkCreateImage(dev, &ci, NULL, &i.img));
    VkMemoryRequirements r;
    vkGetImageMemoryRequirements(dev, i.img, &r);
    VkMemoryAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = r.size,
                               .memoryTypeIndex = mem_type(r.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)};
    CK(vkAllocateMemory(dev, &ai, NULL, &i.mem));
    CK(vkBindImageMemory(dev, i.img, i.mem, 0));
    VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = (uint64_t)w * h * bytes,
                             .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT};
    CK(vkCreateBuffer(dev, &bi, NULL, &i.buf));
    vkGetBufferMemoryRequirements(dev, i.buf, &r);
    ai.allocationSize = r.size;
    ai.memoryTypeIndex = mem_type(r.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT |
                                                        VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
    CK(vkAllocateMemory(dev, &ai, NULL, &i.bmem));
    CK(vkBindBufferMemory(dev, i.buf, i.bmem, 0));
    CK(vkMapMemory(dev, i.bmem, 0, VK_WHOLE_SIZE, 0, (void **)&i.map));
    return i;
}

static void free_img(Img *i) {
    vkDestroyImage(dev, i->img, NULL), vkFreeMemory(dev, i->mem, NULL);
    vkDestroyBuffer(dev, i->buf, NULL), vkFreeMemory(dev, i->bmem, NULL);
}

static uint16_t half(float v) {
    union { float f; uint32_t u; } a = {v};
    uint32_t s = a.u >> 16 & 0x8000;
    int e = (int)(a.u >> 23 & 255) - 112;
    return (uint16_t)(e <= 0 ? s : s | (uint32_t)e << 10 | (a.u >> 13 & 0x3ff));
}

static void check(int ok, const char *what) {
    if (ok || *spoil) return;
    failures++;
    printf("  FAIL: %s\n", what);
}

static void barrier(VkCommandBuffer cb) {
    const VkAccessFlags2 rw = VK_ACCESS_2_MEMORY_WRITE_BIT | VK_ACCESS_2_MEMORY_READ_BIT;
    VkMemoryBarrier2 m = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                          .srcAccessMask = rw, .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, .dstAccessMask = rw};
    VkDependencyInfo d = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &m};
    vkCmdPipelineBarrier2(cb, &d);
}
