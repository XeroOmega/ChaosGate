#pragma once
#include <cstddef>
#include <cstdint>
#include <vulkan/vulkan.h>

namespace cg::smoothfields {

bool Enabled();
void SetSettings(bool enabled, int taps, float softness);
void ReadIniSettings();

// Called from shaderpatch::CreateVk after the stock VkShaderModule is created.
void OnShaderModuleCreated(VkDevice device, VkShaderModule mod, size_t codeSize, uint64_t hash);

// Vulkan pipeline hooks: keep stock pipeline alongside smoothed pipeline and swap at draw time.
void OnCreateGraphicsPipelines(VkDevice device, PFN_vkCreateShaderModule createModule,
                               PFN_vkDestroyShaderModule destroyModule,
                               PFN_vkCreateGraphicsPipelines createPipelines,
                               PFN_vkDestroyPipeline destroyPipeline,
                               uint32_t count, const VkGraphicsPipelineCreateInfo* infos,
                               const VkAllocationCallbacks* alloc, const VkPipeline* pipelines);
VkPipeline ResolvePipeline(VkDevice device, PFN_vkCreateShaderModule createModule,
                           PFN_vkDestroyShaderModule destroyModule,
                           PFN_vkCreateGraphicsPipelines createPipelines,
                           PFN_vkDestroyPipeline destroyPipeline,
                           VkPipeline stockPipeline);
void OnDestroyPipeline(VkDevice device, PFN_vkDestroyPipeline destroyPipeline, VkPipeline pipeline);
void OnDeviceDestroyed(VkDevice device, PFN_vkDestroyPipeline destroyPipeline);

} // namespace cg::smoothfields
