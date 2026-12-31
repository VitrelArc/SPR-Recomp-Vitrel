// The mask for FSR's upscaling (vk_upscale_mask.h): one compute pass.
#include "vk_upscale_mask.h"

#include <string.h>

#include "fsr3_reactive_spv.h"
#include "host.h"

static struct { int ok; VkDescriptorSetLayout dsl; VkPipelineLayout pl; VkPipeline pipe; VkSampler samp; } M = {.ok = -1};
typedef struct { float w, h, last_w, last_h, gain, limit; int32_t linear; } Push;

static int init(void) {
    if (M.ok >= 0) return M.ok;
    M.ok = 0;
    VkDevice d = vk_ctx()->device;
    VkFormatProperties fp;
    vkGetPhysicalDeviceFormatProperties(vk_ctx()->phys, VK_FORMAT_R8_UNORM, &fp);
    VkDescriptorSetLayoutBinding b[4];
    for (uint32_t i = 0; i < 4; i++)
        b[i] = (VkDescriptorSetLayoutBinding){i, i < 3 ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                                              1, VK_SHADER_STAGE_COMPUTE_BIT, NULL};
    VkDescriptorSetLayoutCreateInfo dci = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
                                           .flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR,
                                           .bindingCount = 4, .pBindings = b};
    VkPushConstantRange pr = {VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(Push)};
    VkSamplerCreateInfo si = {.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO, .magFilter = VK_FILTER_LINEAR, .minFilter = VK_FILTER_LINEAR,
                              .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                              .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE};
    VkShaderModuleCreateInfo mi = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = sizeof fsr3_reactive_spv,
                                   .pCode = fsr3_reactive_spv};
    VkShaderModule m = VK_NULL_HANDLE;
    if (!(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) || !vk_pipeline_push_fn() ||
        vkCreateDescriptorSetLayout(d, &dci, NULL, &M.dsl) != VK_SUCCESS)
        goto fail;
    VkPipelineLayoutCreateInfo li = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1,
                                     .pSetLayouts = &M.dsl, .pushConstantRangeCount = 1, .pPushConstantRanges = &pr};
    if (vkCreatePipelineLayout(d, &li, NULL, &M.pl) != VK_SUCCESS || vkCreateSampler(d, &si, NULL, &M.samp) != VK_SUCCESS ||
        vkCreateShaderModule(d, &mi, NULL, &m) != VK_SUCCESS)
        goto fail;
    VkComputePipelineCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
                                      .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                                                .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = m, .pName = "main"},
                                      .layout = M.pl};
    VkResult r = vkCreateComputePipelines(d, VK_NULL_HANDLE, 1, &ci, NULL, &M.pipe);
    vkDestroyShaderModule(d, m, NULL);
    if (r == VK_SUCCESS) return M.ok = 1;
fail:
    rt_log("upscaler: the mask of what moves without motion vectors could not be set up: FSR works without it");
    return 0;
}

int vk_upscale_mask_record(VkCommandBuffer cb, const VkUpscaleMask *m) {
    if (!init()) return 0;
    const VkImageView v[4] = {m->color, m->last, m->motion, m->mask};
    VkDescriptorImageInfo ii[4];
    VkWriteDescriptorSet wr[4];
    for (uint32_t i = 0; i < 4; i++) {
        ii[i] = (VkDescriptorImageInfo){i < 3 ? M.samp : VK_NULL_HANDLE, v[i], VK_IMAGE_LAYOUT_GENERAL};
        wr[i] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = i, .descriptorCount = 1,
                                       .descriptorType = i < 3 ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER
                                                               : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                                       .pImageInfo = &ii[i]};
    }
    const Push pc = {(float)m->w, (float)m->h, (float)m->last_w, (float)m->last_h, 8.0f, 0.9f, m->linear != 0};   // AMD: keep it below 1
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, M.pipe);
    rec_push(vk_pipeline_push_fn(), cb, VK_PIPELINE_BIND_POINT_COMPUTE, M.pl, 0, 4, wr);
    vkCmdPushConstants(cb, M.pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, &pc);
    vkCmdDispatch(cb, (m->w + 7) / 8, (m->h + 7) / 8, 1);
    return 1;
}

void vk_upscale_mask_release(void) {
    VkDevice d = vk_ctx()->device;
    if (M.pipe) vkDestroyPipeline(d, M.pipe, NULL);
    if (M.pl) vkDestroyPipelineLayout(d, M.pl, NULL);
    if (M.dsl) vkDestroyDescriptorSetLayout(d, M.dsl, NULL);
    if (M.samp) vkDestroySampler(d, M.samp, NULL);
    memset(&M, 0, sizeof M);
    M.ok = -1;
}
