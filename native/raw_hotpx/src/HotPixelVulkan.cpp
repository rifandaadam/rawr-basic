#include "raw_hotpx/HotPixel.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <stdexcept>
#include <string>
#include <vector>

#include "raw_hotpx.h"
#include "rawr/vk/DeviceObjects.h"

namespace rawr::raw_hotpx {
namespace {

// Mirrors the push constant block of shaders/raw_hotpx.comp.
struct Push {
    std::int32_t size[2];
    std::uint32_t cfa;
    std::uint32_t reserved;
    float black[4];
    float invRange[4];
    float model[4];
    float profileA[4];
    float profileB[4];
};
static_assert(sizeof(Push) == 96, "raw_hotpx push layout");

void check(VkResult result, const char* what) {
    if (result != VK_SUCCESS)
        throw std::runtime_error(std::string("raw_hotpx: ") + what + " (" + std::to_string(result) + ")");
}

}  // namespace

struct HotPixelProcessor::Impl {
    rawr::vk::GpuContext gpu;
    rawr::vk::DeviceObjects objects;
    VkDescriptorSetLayout setLayout = VK_NULL_HANDLE;
    VkPipelineLayout layout = VK_NULL_HANDLE;
    VkPipeline pipeline = VK_NULL_HANDLE;
    VkDescriptorPool pool = VK_NULL_HANDLE;
    std::vector<VkDescriptorSet> sets;

    Impl(const rawr::vk::GpuContext& context, std::uint32_t slotCount) : gpu(context), objects(context.device) {
        if (!gpu.device || !gpu.physicalDevice) throw std::invalid_argument("raw_hotpx: missing device");
        slotCount = std::clamp<std::uint32_t>(slotCount, 1u, 8u);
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
        mi.codeSize = raw_hotpx_spv_size;
        mi.pCode = reinterpret_cast<const std::uint32_t*>(raw_hotpx_spv);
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
        sets.resize(slotCount);
        for (auto& set : sets) {
            VkDescriptorSetLayout setLayouts[1] = {setLayout};
            VkDescriptorSetAllocateInfo ai{};
            ai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
            ai.descriptorPool = pool;
            ai.descriptorSetCount = 1;
            ai.pSetLayouts = setLayouts;
            check(vkAllocateDescriptorSets(gpu.device, &ai, &set), "descriptor set");
        }
    }
};

HotPixelProcessor::HotPixelProcessor(const rawr::vk::GpuContext& gpu, std::uint32_t slots)
    : impl_(new Impl(gpu, slots)) {}
HotPixelProcessor::~HotPixelProcessor() { delete impl_; }

bool HotPixelProcessor::record(const RecordInfo& info) {
    if (!info.commandBuffer || !info.inputView || !info.outputView || info.width < 2 || info.height < 2) return false;
    if (!info.params.enabled || !validParams(info.params) || !validProfile(info.profile)) return false;
    if (info.cfa > 3u) return false;
    auto& d = *impl_;
    VkDescriptorImageInfo images[2] = {};
    images[0] = {VK_NULL_HANDLE, info.inputView, VK_IMAGE_LAYOUT_GENERAL};
    images[1] = {VK_NULL_HANDLE, info.outputView, VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet writes[2]{};
    for (std::uint32_t b = 0; b < 2; ++b) {
        writes[b].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[b].dstSet = d.sets[0];
        writes[b].dstBinding = b;
        writes[b].descriptorCount = 1;
        writes[b].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        writes[b].pImageInfo = &images[b];
    }
    vkUpdateDescriptorSets(d.gpu.device, 2, writes, 0, nullptr);

    Push push{};
    push.size[0] = static_cast<std::int32_t>(info.width);
    push.size[1] = static_cast<std::int32_t>(info.height);
    push.cfa = info.cfa;
    for (int c = 0; c < 4; ++c) {
        push.black[c] = info.black[std::size_t(c)];
        push.invRange[c] = info.invRange[std::size_t(c)];
    }
    push.model[0] = info.params.noise;
    push.model[1] = info.params.sigma;
    push.model[2] = kRaised;
    push.model[3] = info.profile.valid ? 1.0f : 0.0f;
    for (int c = 0; c < 3; ++c) {
        push.profileA[c] = info.profile.a[std::size_t(c)];
        push.profileB[c] = info.profile.b[std::size_t(c)];
    }

    VkMemoryBarrier before{};
    before.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
    before.srcAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
    before.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
    vkCmdPipelineBarrier(info.commandBuffer, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         0, 1, &before, 0, nullptr, 0, nullptr);

    vkCmdBindPipeline(info.commandBuffer, VK_PIPELINE_BIND_POINT_COMPUTE, d.pipeline);
    vkCmdBindDescriptorSets(info.commandBuffer, VK_PIPELINE_BIND_POINT_COMPUTE, d.layout, 0, 1, &d.sets[0], 0,
                            nullptr);
    vkCmdPushConstants(info.commandBuffer, d.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(push), &push);
    const std::uint32_t cellsX = (info.width + 1u) / 2u;
    const std::uint32_t cellsY = (info.height + 1u) / 2u;
    vkCmdDispatch(info.commandBuffer, (cellsX + 7u) / 8u, (cellsY + 7u) / 8u, 1);

    if (info.outputImage != VK_NULL_HANDLE) {
        VkImageMemoryBarrier done{};
        done.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        done.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        done.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
        done.oldLayout = done.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        done.srcQueueFamilyIndex = done.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        done.image = info.outputImage;
        done.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdPipelineBarrier(info.commandBuffer, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 1, &done);
    }
    return true;
}

}  // namespace rawr::raw_hotpx
