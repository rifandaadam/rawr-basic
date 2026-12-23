#include "local_contrast/LocalContrast.h"

#include <algorithm>
#include <cmath>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "lc_ab.h"
#include "lc_apply.h"
#include "lc_base.h"
#include "lc_blur.h"
#include "lc_reduce.h"
#include "lc_sum.h"
#include "rawr/vk/DeviceObjects.h"
#include "rawr/vk/OwnedImage.h"

namespace rawr::local_contrast {
namespace {

// Mirrors LcPush in lc_common.glsl.
struct Push {
    std::uint32_t full[4];
    float params[4];
    std::uint32_t pass[4];
};
static_assert(sizeof(Push) == 48, "local contrast push layout");

void check(VkResult result, const char* what) {
    if (result != VK_SUCCESS)
        throw std::runtime_error(std::string("local_contrast: ") + what + " (" + std::to_string(result) + ")");
}

// The guided-filter luma runs on a roughly 1/4-resolution grid, so its box
// blur (radius = fraction of full width) stays cheap; the radius in base
// pixels is the same fraction of the base width.
constexpr std::uint32_t kBaseShift = 2;
constexpr std::uint32_t kMaxBaseBlurRadius = 128;

// base, blurH, blurV, ab, blurH2, blurV2, apply, wgif-sum, wgif-reduce.
constexpr std::uint32_t kSetsPerSlot = 9;
// Max WGIF partial sums per slot (x8*y8 workgroups at 1/4 base res).
constexpr std::uint32_t kMaxWgifGroups = 1u << 20;

}  // namespace

struct LocalContrastProcessor::Impl {
    rawr::vk::GpuContext gpu;
    rawr::vk::DeviceObjects objects;
    VkDescriptorSetLayout setLayout = VK_NULL_HANDLE;
    VkPipelineLayout layout = VK_NULL_HANDLE;
    VkPipeline base = VK_NULL_HANDLE, blur = VK_NULL_HANDLE, ab = VK_NULL_HANDLE, apply = VK_NULL_HANDLE;
    VkPipeline sum = VK_NULL_HANDLE, reduce = VK_NULL_HANDLE;
    VkSampler sampler = VK_NULL_HANDLE;
    VkDescriptorPool pool = VK_NULL_HANDLE;

    struct Slot {
        rawr::vk::DeviceObjects images;
        std::uint32_t fullW = 0, fullH = 0, baseW = 0, baseH = 0;
        rawr::vk::OwnedImage luma, blurred, scratch, coef;
        VkBuffer partial = VK_NULL_HANDLE, global = VK_NULL_HANDLE;
        std::uint32_t groupCount = 0;
        VkDescriptorSet sets[kSetsPerSlot]{};
        bool initialized = false;
    };
    std::vector<Slot> slots;

    std::uint32_t memoryType(std::uint32_t bits, VkMemoryPropertyFlags flags) const {
        VkPhysicalDeviceMemoryProperties props{};
        vkGetPhysicalDeviceMemoryProperties(gpu.physicalDevice, &props);
        for (std::uint32_t i = 0; i < props.memoryTypeCount; ++i)
            if ((bits & (1u << i)) && (props.memoryTypes[i].propertyFlags & flags) == flags) return i;
        throw std::runtime_error("local_contrast: no memory type");
    }

    Impl(const rawr::vk::GpuContext& context, std::uint32_t slotCount) : gpu(context), objects(context.device) {
        if (!gpu.device || !gpu.physicalDevice) throw std::invalid_argument("local_contrast: missing device");
        slotCount = std::clamp<std::uint32_t>(slotCount, 1u, kMaxSlots);
        std::vector<VkDescriptorSetLayoutBinding> bindings;
        for (std::uint32_t b = 0; b < 8; ++b) {
            VkDescriptorSetLayoutBinding binding{};
            binding.binding = b;
            binding.descriptorType =
                b < 4 ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE
                      : (b < 6 ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER);
            binding.descriptorCount = 1;
            binding.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
            bindings.push_back(binding);
        }
        VkDescriptorSetLayoutCreateInfo lci{};
        lci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
        lci.bindingCount = static_cast<std::uint32_t>(bindings.size());
        lci.pBindings = bindings.data();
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
        base = pipeline(lc_base_spv, lc_base_spv_size);
        blur = pipeline(lc_blur_spv, lc_blur_spv_size);
        ab = pipeline(lc_ab_spv, lc_ab_spv_size);
        apply = pipeline(lc_apply_spv, lc_apply_spv_size);
        sum = pipeline(lc_sum_spv, lc_sum_spv_size);
        reduce = pipeline(lc_reduce_spv, lc_reduce_spv_size);

        VkSamplerCreateInfo si{};
        si.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
        si.magFilter = si.minFilter = VK_FILTER_LINEAR;
        si.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
        si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        si.maxLod = 0.0f;
        check(vkCreateSampler(gpu.device, &si, nullptr, &sampler), "sampler");
        objects.adoptSampler(sampler);

        const std::uint32_t sets = slotCount * kSetsPerSlot;
        const VkDescriptorPoolSize sizes[] = {{VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, sets * 4u},
                                              {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, sets * 2u},
                                              {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, sets * 2u}};
        VkDescriptorPoolCreateInfo poolInfo{};
        poolInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
        poolInfo.maxSets = sets;
        poolInfo.poolSizeCount = 3;
        poolInfo.pPoolSizes = sizes;
        check(vkCreateDescriptorPool(gpu.device, &poolInfo, nullptr, &pool), "descriptor pool");
        objects.adoptDescriptorPool(pool);
        slots.resize(slotCount);
        for (auto& slot : slots) {
            std::vector<VkDescriptorSetLayout> layouts(kSetsPerSlot, setLayout);
            VkDescriptorSetAllocateInfo ai{};
            ai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
            ai.descriptorPool = pool;
            ai.descriptorSetCount = kSetsPerSlot;
            ai.pSetLayouts = layouts.data();
            check(vkAllocateDescriptorSets(gpu.device, &ai, slot.sets), "descriptor sets");
        }
    }

    VkPipeline pipeline(const unsigned char* code, std::size_t size) {
        VkShaderModuleCreateInfo mi{};
        mi.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
        mi.codeSize = size;
        mi.pCode = reinterpret_cast<const std::uint32_t*>(code);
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
        VkPipeline out = VK_NULL_HANDLE;
        check(vkCreateComputePipelines(gpu.device, VK_NULL_HANDLE, 1, &ci, nullptr, &out), "pipeline");
        return objects.adoptPipeline(out);
    }

    void ensureImages(Slot& slot, std::uint32_t fullW, std::uint32_t fullH) {
        if (slot.fullW == fullW && slot.fullH == fullH) return;
        rawr::vk::DeviceObjects fresh(gpu.device);
        const VkImageUsageFlags usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        const std::uint32_t w = std::max(1u, (fullW + (1u << kBaseShift) - 1) >> kBaseShift);
        const std::uint32_t h = std::max(1u, (fullH + (1u << kBaseShift) - 1) >> kBaseShift);
        const auto make = [&](std::uint32_t iw, std::uint32_t ih) {
            return fresh.adoptOwnedImage(rawr::vk::createOwnedImage(gpu.physicalDevice, gpu.device, iw, ih,
                                                                   VK_FORMAT_R16G16B16A16_SFLOAT, usage));
        };
        slot.luma = make(w, h);
        slot.blurred = make(w, h);
        slot.scratch = make(w, h);
        slot.coef = make(w, h);
        // WGIF partial sums: one float per 8x8 base workgroup, plus a 1-float mean.
        const std::uint32_t gx = (w + 7u) / 8u, gy = (h + 7u) / 8u;
        slot.groupCount = std::min<std::uint32_t>(gx * gy, kMaxWgifGroups);
        const auto makeBuffer = [&](VkDeviceSize bytes) -> VkBuffer {
            VkBufferCreateInfo bi{};
            bi.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
            bi.size = bytes;
            bi.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
            bi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
            VkBuffer buf = VK_NULL_HANDLE;
            check(vkCreateBuffer(gpu.device, &bi, nullptr, &buf), "buffer");
            fresh.adoptBuffer(buf);
            VkMemoryRequirements req{};
            vkGetBufferMemoryRequirements(gpu.device, buf, &req);
            VkMemoryAllocateInfo ai{};
            ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
            ai.allocationSize = req.size;
            ai.memoryTypeIndex = memoryType(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
            VkDeviceMemory mem = VK_NULL_HANDLE;
            check(vkAllocateMemory(gpu.device, &ai, nullptr, &mem), "buffer memory");
            fresh.adoptMemory(mem);
            check(vkBindBufferMemory(gpu.device, buf, mem, 0), "buffer bind");
            return buf;
        };
        slot.partial = makeBuffer(VkDeviceSize(slot.groupCount) * sizeof(float));
        slot.global = makeBuffer(16);
        slot.images = std::move(fresh);
        slot.fullW = fullW;
        slot.fullH = fullH;
        slot.baseW = w;
        slot.baseH = h;
        slot.initialized = false;
    }

    void write(VkDescriptorSet set, std::initializer_list<std::pair<std::uint32_t, VkImageView>> items) {
        VkDescriptorImageInfo infos[6]{};
        VkWriteDescriptorSet writes[6]{};
        std::uint32_t n = 0;
        for (const auto& [binding, view] : items) {
            const bool sampled = binding >= 4;
            infos[n] = {sampled ? sampler : VK_NULL_HANDLE, view, VK_IMAGE_LAYOUT_GENERAL};
            writes[n] = {};
            writes[n].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            writes[n].dstSet = set;
            writes[n].dstBinding = binding;
            writes[n].descriptorCount = 1;
            writes[n].descriptorType =
                sampled ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
            writes[n].pImageInfo = &infos[n];
            ++n;
        }
        vkUpdateDescriptorSets(gpu.device, n, writes, 0, nullptr);
    }

    void writeBuffer(VkDescriptorSet set, std::uint32_t binding, VkBuffer buffer, VkDeviceSize size) {
        VkDescriptorBufferInfo info{buffer, 0, size};
        VkWriteDescriptorSet write{};
        write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        write.dstSet = set;
        write.dstBinding = binding;
        write.descriptorCount = 1;
        write.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        write.pBufferInfo = &info;
        vkUpdateDescriptorSets(gpu.device, 1, &write, 0, nullptr);
    }
};

LocalContrastProcessor::LocalContrastProcessor(const rawr::vk::GpuContext& gpu, std::uint32_t slots)
    : impl_(std::make_unique<Impl>(gpu, slots)) {}
LocalContrastProcessor::~LocalContrastProcessor() = default;

bool LocalContrastProcessor::record(const LocalContrastRecordInfo& info) {
    if (!validParams(info.params) || !active(info.params) || !info.commandBuffer || !info.measure.view ||
        info.width == 0 || info.height == 0 || info.targetCount < 1 || info.targetCount > 2)
        return false;
    for (std::uint32_t t = 0; t < info.targetCount; ++t)
        if (!info.targets[t].image || !info.targets[t].view) return false;
    if (info.targetCount == 2 && info.targets[0].image == info.targets[1].image) return false;
    auto& d = *impl_;
    auto& slot = d.slots[std::min<std::size_t>(info.slot, d.slots.size() - 1)];
    d.ensureImages(slot, info.width, info.height);
    const VkCommandBuffer cmd = info.commandBuffer;

    const std::uint32_t blurR = std::clamp<std::uint32_t>(
        std::uint32_t(std::lround(info.params.radius * float(slot.baseW))), 1u, kMaxBaseBlurRadius);

    Push push{};
    push.full[0] = info.width;
    push.full[1] = info.height;
    push.full[2] = slot.baseW;
    push.full[3] = slot.baseH;
    push.params[0] = info.params.radius;
    push.params[1] = info.params.edges;
    push.params[2] = info.params.detail;
    push.params[3] = info.params.thrs;

    // One descriptor set per pass, written once (never rebound mid-recording).
    d.write(slot.sets[0], {{0, slot.luma.view}, {2, info.measure.view}});
    d.write(slot.sets[1], {{0, slot.blurred.view}, {4, slot.luma.view}});
    d.write(slot.sets[2], {{0, slot.scratch.view}, {4, slot.blurred.view}});
    d.write(slot.sets[3], {{0, slot.coef.view}, {4, slot.scratch.view}});
    d.write(slot.sets[4], {{0, slot.blurred.view}, {4, slot.coef.view}});
    d.write(slot.sets[5], {{0, slot.scratch.view}, {4, slot.blurred.view}});
    d.write(slot.sets[6],
            {{0, info.targets[0].view}, {1, info.targets[info.targetCount - 1].view}, {5, slot.scratch.view}});
    // WGIF weight normalisation: sum(1/(var+e)) over the base grid.
    d.write(slot.sets[7], {{0, slot.scratch.view}});
    d.writeBuffer(slot.sets[3], 7, slot.global, 16);
    d.writeBuffer(slot.sets[7], 6, slot.partial, VkDeviceSize(slot.groupCount) * sizeof(float));
    d.writeBuffer(slot.sets[8], 6, slot.partial, VkDeviceSize(slot.groupCount) * sizeof(float));
    d.writeBuffer(slot.sets[8], 7, slot.global, 16);

    {
        std::vector<VkImageMemoryBarrier> barriers;
        for (const VkImage image : {slot.luma.image, slot.blurred.image, slot.scratch.image, slot.coef.image}) {
            VkImageMemoryBarrier b{};
            b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            b.srcAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
            b.dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
            b.oldLayout = slot.initialized ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_UNDEFINED;
            b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
            b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            b.image = image;
            b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            barriers.push_back(b);
        }
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0,
                             nullptr, 0, nullptr, static_cast<std::uint32_t>(barriers.size()), barriers.data());
        slot.initialized = true;
    }

    const auto memory = [&] {
        VkMemoryBarrier b{};
        b.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
        b.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &b,
                             0, nullptr, 0, nullptr);
    };
    const auto dispatch = [&](VkPipeline pipeline, VkDescriptorSet set, std::uint32_t w, std::uint32_t h,
                              std::uint32_t group) {
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, d.layout, 0, 1, &set, 0, nullptr);
        vkCmdPushConstants(cmd, d.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(push), &push);
        vkCmdDispatch(cmd, (w + group - 1) / group, (h + group - 1) / group, 1);
    };

    // 1. base luma (I, I^2), downsampled.
    push.pass[0] = 0;
    push.pass[1] = 1u << kBaseShift;
    push.pass[2] = 0;
    push.pass[3] = 0;
    dispatch(d.base, slot.sets[0], slot.baseW, slot.baseH, 8);
    memory();

    // 2-3. separable blur of (I, I^2).
    push.pass[0] = blurR;
    push.pass[2] = 1;
    push.pass[3] = 0;
    dispatch(d.blur, slot.sets[1], slot.baseW, slot.baseH, 8);
    memory();
    push.pass[2] = 0;
    push.pass[3] = 1;
    dispatch(d.blur, slot.sets[2], slot.baseW, slot.baseH, 8);
    memory();

    // 4. WGIF weight normalisation: C = mean(1/(var + e)) over the base grid.
    //    lc_sum: per-workgroup partial sums of 1/(var+e) from the blurred luma.
    //    lc_reduce: sum the partials into global[0] = C.
    push.pass[0] = 0;
    push.pass[1] = 0;
    dispatch(d.sum, slot.sets[7], slot.baseW, slot.baseH, 8);
    memory();
    push.pass[0] = slot.groupCount;
    push.pass[1] = slot.baseW * slot.baseH;
    {
        // lc_reduce is a single workgroup of 256 threads over all partials.
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, d.reduce);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, d.layout, 0, 1, &slot.sets[8], 0, nullptr);
        vkCmdPushConstants(cmd, d.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(push), &push);
        vkCmdDispatch(cmd, 1, 1, 1);
    }
    memory();

    // 5. WGIF guided-filter coefficients (a, b).
    dispatch(d.ab, slot.sets[3], slot.baseW, slot.baseH, 8);
    memory();

    // 5-6. separable blur of (a, b); final ab in slot.scratch.
    push.pass[0] = blurR;
    push.pass[1] = 0;
    push.pass[2] = 1;
    push.pass[3] = 0;
    dispatch(d.blur, slot.sets[4], slot.baseW, slot.baseH, 8);
    memory();
    push.pass[2] = 0;
    push.pass[3] = 1;
    dispatch(d.blur, slot.sets[5], slot.baseW, slot.baseH, 8);
    memory();

    // 7. detail combine at full resolution; ab is binding 5 (slot.scratch).
    push.pass[0] = info.targetCount;
    dispatch(d.apply, slot.sets[6], info.width, info.height, 16);

    VkImageMemoryBarrier done[2]{};
    for (std::uint32_t t = 0; t < info.targetCount; ++t) {
        done[t] = {};
        done[t].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        done[t].srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        done[t].dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT;
        done[t].oldLayout = done[t].newLayout = VK_IMAGE_LAYOUT_GENERAL;
        done[t].srcQueueFamilyIndex = done[t].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        done[t].image = info.targets[t].image;
        done[t].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    }
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
                         nullptr, info.targetCount, done);
    return true;
}

}  // namespace rawr::local_contrast
