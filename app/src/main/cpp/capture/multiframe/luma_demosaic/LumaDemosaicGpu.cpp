#include "capture/multiframe/luma_demosaic/LumaDemosaicGpu.h"

#include <stdexcept>
#include <string>

#include "diagnostics/logging/NativeLog.h"
#include "luma_demosaic_swap.h"

namespace rawrcam::capture::multiframe {
namespace {
constexpr std::uint32_t kLocal = 8;

void check(VkResult result, const char* operation) {
    if (result != VK_SUCCESS) throw std::runtime_error(std::string(operation) + " VkResult=" + std::to_string(result));
}

std::uint32_t groups(std::uint32_t extent) { return (extent + kLocal - 1) / kLocal; }

void memoryBarrier(VkCommandBuffer command, VkAccessFlags src, VkAccessFlags dst, VkPipelineStageFlags srcStage,
                   VkPipelineStageFlags dstStage) {
    VkMemoryBarrier barrier{};
    barrier.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
    barrier.srcAccessMask = src;
    barrier.dstAccessMask = dst;
    vkCmdPipelineBarrier(command, srcStage, dstStage, 0, 1, &barrier, 0, nullptr, 0, nullptr);
}
}  // namespace

LumaDemosaicGpu::~LumaDemosaicGpu() { reset(); }

void LumaDemosaicGpu::initialize(VkPhysicalDevice physical, VkDevice device, std::uint32_t queueFamily,
                                 Submit submit) {
    reset();
    if (!physical || !device || !submit) throw std::invalid_argument("luma demosaic: invalid initialize");
    physical_ = physical;
    device_ = device;
    queueFamily_ = queueFamily;
    submit_ = std::move(submit);

    VkDescriptorSetLayoutBinding bindings[3]{};
    for (std::uint32_t i = 0; i < 3; ++i) {
        bindings[i].binding = i;
        bindings[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        bindings[i].descriptorCount = 1;
        bindings[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    }
    VkDescriptorSetLayoutCreateInfo layoutInfo{};
    layoutInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    layoutInfo.bindingCount = 3;
    layoutInfo.pBindings = bindings;
    check(vkCreateDescriptorSetLayout(device_, &layoutInfo, nullptr, &descriptorLayout_), "luma demosaic layout");

    VkPipelineLayoutCreateInfo pipelineLayoutInfo{};
    pipelineLayoutInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    pipelineLayoutInfo.setLayoutCount = 1;
    pipelineLayoutInfo.pSetLayouts = &descriptorLayout_;
    check(vkCreatePipelineLayout(device_, &pipelineLayoutInfo, nullptr, &pipelineLayout_),
          "luma demosaic pipeline layout");

    VkShaderModuleCreateInfo moduleInfo{};
    moduleInfo.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    moduleInfo.codeSize = luma_demosaic_swap_spv_size;
    moduleInfo.pCode = reinterpret_cast<const std::uint32_t*>(luma_demosaic_swap_spv);
    VkShaderModule module = VK_NULL_HANDLE;
    check(vkCreateShaderModule(device_, &moduleInfo, nullptr, &module), "luma demosaic shader module");
    VkPipelineShaderStageCreateInfo stage{};
    stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    stage.module = module;
    stage.pName = "main";
    VkComputePipelineCreateInfo info{};
    info.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
    info.stage = stage;
    info.layout = pipelineLayout_;
    const VkResult result = vkCreateComputePipelines(device_, VK_NULL_HANDLE, 1, &info, nullptr, &pipeline_);
    vkDestroyShaderModule(device_, module, nullptr);
    check(result, "luma demosaic compute pipeline");

    VkDescriptorPoolSize poolSizes[] = {{VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 3}};
    VkDescriptorPoolCreateInfo poolInfo{};
    poolInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    poolInfo.maxSets = 1;
    poolInfo.poolSizeCount = 1;
    poolInfo.pPoolSizes = poolSizes;
    check(vkCreateDescriptorPool(device_, &poolInfo, nullptr, &descriptorPool_), "luma demosaic descriptor pool");
    VkDescriptorSetAllocateInfo setInfo{};
    setInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    setInfo.descriptorPool = descriptorPool_;
    setInfo.descriptorSetCount = 1;
    setInfo.pSetLayouts = &descriptorLayout_;
    check(vkAllocateDescriptorSets(device_, &setInfo, &descriptorSet_), "luma demosaic descriptor set");

    VkCommandPoolCreateInfo commandPoolInfo{};
    commandPoolInfo.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    commandPoolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    commandPoolInfo.queueFamilyIndex = queueFamily_;
    check(vkCreateCommandPool(device_, &commandPoolInfo, nullptr, &commandPool_), "luma demosaic command pool");
    VkCommandBufferAllocateInfo commandInfo{};
    commandInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    commandInfo.commandPool = commandPool_;
    commandInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    commandInfo.commandBufferCount = 1;
    check(vkAllocateCommandBuffers(device_, &commandInfo, &command_), "luma demosaic command buffer");
    VkFenceCreateInfo fenceInfo{};
    fenceInfo.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    fenceInfo.flags = VK_FENCE_CREATE_SIGNALED_BIT;
    check(vkCreateFence(device_, &fenceInfo, nullptr, &fence_), "luma demosaic fence");
}

bool LumaDemosaicGpu::run(VkImage rgbImage, VkImageView rgbView, VkImageView demosaicView, std::uint32_t width,
                          std::uint32_t height) {
    (void)rgbImage;
    if (!device_ || !submit_ || !rgbView || !demosaicView || !width || !height) return false;
    try {
        const VkImageView views[3] = {rgbView, demosaicView, rgbView};
        VkDescriptorImageInfo infos[3]{};
        VkWriteDescriptorSet writes[3]{};
        for (std::uint32_t i = 0; i < 3; ++i) {
            infos[i].imageView = views[i];
            infos[i].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
            writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            writes[i].dstSet = descriptorSet_;
            writes[i].dstBinding = i;
            writes[i].descriptorCount = 1;
            writes[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
            writes[i].pImageInfo = &infos[i];
        }
        vkUpdateDescriptorSets(device_, 3, writes, 0, nullptr);

        check(vkResetCommandBuffer(command_, 0), "luma demosaic reset command");
        VkCommandBufferBeginInfo begin{};
        begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        check(vkBeginCommandBuffer(command_, &begin), "luma demosaic begin");
        // The merge/transfer wrote rgb before this run; make those writes visible to the swap.
        memoryBarrier(command_, VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
                      VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
        vkCmdBindPipeline(command_, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline_);
        vkCmdBindDescriptorSets(command_, VK_PIPELINE_BIND_POINT_COMPUTE, pipelineLayout_, 0, 1, &descriptorSet_, 0,
                                nullptr);
        vkCmdDispatch(command_, groups(width), groups(height), 1);
        // Visible to the projection / RGB prepare that follow.
        memoryBarrier(command_, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
                      VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
        check(vkEndCommandBuffer(command_), "luma demosaic end");
        VkSubmitInfo submitInfo{};
        submitInfo.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        submitInfo.commandBufferCount = 1;
        submitInfo.pCommandBuffers = &command_;
        check(vkResetFences(device_, 1, &fence_), "luma demosaic reset fence");
        submit_(submitInfo, fence_);
        check(vkWaitForFences(device_, 1, &fence_, VK_TRUE, UINT64_MAX), "luma demosaic wait");
        return true;
    } catch (const std::exception& e) {
        LOGE("LUMA_DEMOSAIC_SWAP_FAIL %s", e.what());
        return false;
    }
}

void LumaDemosaicGpu::reset() noexcept {
    if (!device_) return;
    if (pipeline_) vkDestroyPipeline(device_, pipeline_, nullptr);
    if (pipelineLayout_) vkDestroyPipelineLayout(device_, pipelineLayout_, nullptr);
    if (descriptorLayout_) vkDestroyDescriptorSetLayout(device_, descriptorLayout_, nullptr);
    if (descriptorPool_) vkDestroyDescriptorPool(device_, descriptorPool_, nullptr);
    if (commandPool_) vkDestroyCommandPool(device_, commandPool_, nullptr);
    if (fence_) vkDestroyFence(device_, fence_, nullptr);
    pipeline_ = VK_NULL_HANDLE;
    pipelineLayout_ = VK_NULL_HANDLE;
    descriptorLayout_ = VK_NULL_HANDLE;
    descriptorPool_ = VK_NULL_HANDLE;
    descriptorSet_ = VK_NULL_HANDLE;
    commandPool_ = VK_NULL_HANDLE;
    command_ = VK_NULL_HANDLE;
    fence_ = VK_NULL_HANDLE;
    device_ = VK_NULL_HANDLE;
    physical_ = VK_NULL_HANDLE;
    submit_ = {};
}

}  // namespace rawrcam::capture::multiframe
