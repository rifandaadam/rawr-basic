#include "adaptive_tone/AdaptiveTone.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <stdexcept>
#include <string>
#include <vector>

#include "at_apply.h"
#include "rawr/vk/DeviceObjects.h"

namespace rawr::adaptive_tone {
namespace {

// Mirrors AtPush in at_apply.comp.
struct Push {
    float size[4];
    float m0[4];
    float m1[4];
    float m2[4];
    float curve[4];
};
static_assert(sizeof(Push) == 80, "adaptive tone push layout");

void check(VkResult result, const char* what) {
    if (result != VK_SUCCESS)
        throw std::runtime_error(std::string("adaptive_tone: ") + what + " (" + std::to_string(result) + ")");
}

}  // namespace

struct AdaptiveToneProcessor::Impl {
    rawr::vk::GpuContext gpu;
    rawr::vk::DeviceObjects objects;
    VkDescriptorSetLayout setLayout = VK_NULL_HANDLE;
    VkPipelineLayout layout = VK_NULL_HANDLE;
    VkPipeline pipeline = VK_NULL_HANDLE;
    VkDescriptorPool pool = VK_NULL_HANDLE;
    struct Slot {
        VkDescriptorSet set = VK_NULL_HANDLE;
    };
    std::vector<Slot> slots;

    Impl(const rawr::vk::GpuContext& context, std::uint32_t slotCount) : gpu(context), objects(context.device) {
        if (!gpu.device || !gpu.physicalDevice) throw std::invalid_argument("adaptive_tone: missing device");
        slotCount = std::clamp<std::uint32_t>(slotCount, 1u, kMaxSlots);
        VkDescriptorSetLayoutBinding bindings[2]{};
        for (std::uint32_t b = 0; b < 2; ++b) {
            bindings[b].binding = b;
            bindings[b].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
            bindings[b].descriptorCount = 1;
            bindings[b].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
        }
        VkDescriptorSetLayoutCreateInfo lci{};
        lci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
        lci.bindingCount = 2;
        lci.pBindings = bindings;
        check(vkCreateDescriptorSetLayout(gpu.device, &lci, nullptr, &setLayout), "set layout");
        objects.adoptDescriptorSetLayout(setLayout);
        VkPushConstantRange range{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(Push)};
        VkPipelineLayoutCreateInfo pci{};
        pci.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
        pci.setLayoutCount = 1;
        pci.pSetLayouts = &setLayout;
        pci.pushConstantRangeCount = 1;
        pci.pPushConstantRanges = &range;
        check(vkCreatePipelineLayout(gpu.device, &pci, nullptr, &layout), "pipeline layout");
        objects.adoptPipelineLayout(layout);

        VkShaderModuleCreateInfo mi{};
        mi.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
        mi.codeSize = at_apply_spv_size;
        mi.pCode = reinterpret_cast<const std::uint32_t*>(at_apply_spv);
        VkShaderModule module = VK_NULL_HANDLE;
        check(vkCreateShaderModule(gpu.device, &mi, nullptr, &module), "shader module");
        objects.adoptShaderModule(module);
        VkComputePipelineCreateInfo ci{};
        ci.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
        ci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        ci.stage.module = module;
        ci.stage.pName = "main";
        ci.layout = layout;
        check(vkCreateComputePipelines(gpu.device, VK_NULL_HANDLE, 1, &ci, nullptr, &pipeline), "pipeline");
        objects.adoptPipeline(pipeline);

        const VkDescriptorPoolSize sizes[] = {{VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, slotCount * 2u}};
        VkDescriptorPoolCreateInfo poolInfo{};
        poolInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
        poolInfo.maxSets = slotCount;
        poolInfo.poolSizeCount = 1;
        poolInfo.pPoolSizes = sizes;
        check(vkCreateDescriptorPool(gpu.device, &poolInfo, nullptr, &pool), "descriptor pool");
        objects.adoptDescriptorPool(pool);
        slots.resize(slotCount);
        for (auto& slot : slots) {
            VkDescriptorSetLayout setLayouts[1] = {setLayout};
            VkDescriptorSetAllocateInfo ai{};
            ai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
            ai.descriptorPool = pool;
            ai.descriptorSetCount = 1;
            ai.pSetLayouts = setLayouts;
            check(vkAllocateDescriptorSets(gpu.device, &ai, &slot.set), "descriptor set");
        }
    }
};

AdaptiveToneProcessor::AdaptiveToneProcessor(const rawr::vk::GpuContext& gpu, std::uint32_t slots)
    : impl_(std::make_unique<Impl>(gpu, slots)) {}
AdaptiveToneProcessor::~AdaptiveToneProcessor() = default;

bool AdaptiveToneProcessor::record(const RecordInfo& info) {
    if (!info.commandBuffer || info.width == 0 || info.height == 0 || info.targetCount < 1 || info.targetCount > 2)
        return false;
    if (!std::isfinite(info.liftEv) || info.liftEv <= 0.0f || !std::isfinite(info.keyEv) ||
        !std::isfinite(info.highlightEv) || !(info.aePostGain > 0.0f) || !std::isfinite(info.aePostGain))
        return false;
    for (std::uint32_t t = 0; t < info.targetCount; ++t)
        if (!info.targets[t].image || !info.targets[t].view) return false;
    if (info.targetCount == 2 && info.targets[0].image == info.targets[1].image) return false;
    auto& d = *impl_;
    auto& slot = d.slots[std::min<std::size_t>(info.slot, d.slots.size() - 1)];

    // Both binding 0 and 1 are storage images (target0, target1).
    VkDescriptorImageInfo infos[2]{};
    for (std::uint32_t t = 0; t < 2; ++t) {
        const VkImageView view = t < info.targetCount ? info.targets[t].view : info.targets[0].view;
        infos[t] = {VK_NULL_HANDLE, view, VK_IMAGE_LAYOUT_GENERAL};
    }
    VkWriteDescriptorSet writes[2]{};
    for (std::uint32_t t = 0; t < 2; ++t) {
        writes[t].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[t].dstSet = slot.set;
        writes[t].dstBinding = t;
        writes[t].descriptorCount = 1;
        writes[t].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        writes[t].pImageInfo = &infos[t];
    }
    vkUpdateDescriptorSets(d.gpu.device, 2, writes, 0, nullptr);

    Push push{};
    push.size[0] = float(info.width);
    push.size[1] = float(info.height);
    push.size[2] = float(info.targetCount);
    for (int c = 0; c < 3; ++c)
        for (int r = 0; r < 3; ++r) {
            const float v = info.cameraToWorking[std::size_t(c * 3 + r)];
            (c == 0 ? push.m0 : c == 1 ? push.m1 : push.m2)[r] = v;
        }
    push.curve[0] = info.liftEv;
    push.curve[1] = info.keyEv;
    push.curve[2] = info.highlightEv;
    push.curve[3] = std::log2(info.aePostGain);

    VkMemoryBarrier before{};
    before.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
    before.srcAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
    before.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
    vkCmdPipelineBarrier(info.commandBuffer, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         0, 1, &before, 0, nullptr, 0, nullptr);

    vkCmdBindPipeline(info.commandBuffer, VK_PIPELINE_BIND_POINT_COMPUTE, d.pipeline);
    vkCmdBindDescriptorSets(info.commandBuffer, VK_PIPELINE_BIND_POINT_COMPUTE, d.layout, 0, 1, &slot.set, 0, nullptr);
    vkCmdPushConstants(info.commandBuffer, d.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(push), &push);
    vkCmdDispatch(info.commandBuffer, (info.width + 15) / 16, (info.height + 15) / 16, 1);

    VkImageMemoryBarrier done[2]{};
    for (std::uint32_t t = 0; t < info.targetCount; ++t) {
        done[t].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        done[t].srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        done[t].dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
        done[t].oldLayout = done[t].newLayout = VK_IMAGE_LAYOUT_GENERAL;
        done[t].srcQueueFamilyIndex = done[t].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        done[t].image = info.targets[t].image;
        done[t].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    }
    vkCmdPipelineBarrier(info.commandBuffer, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 0, nullptr, info.targetCount, done);
    return true;
}

}  // namespace rawr::adaptive_tone
