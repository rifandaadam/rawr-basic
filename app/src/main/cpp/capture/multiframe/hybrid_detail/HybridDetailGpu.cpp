#include "capture/multiframe/hybrid_detail/HybridDetailGpu.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <cstring>
#include <stdexcept>
#include <string>

#include "diagnostics/logging/NativeLog.h"
#include "hybrid_detail_apply.h"
#include "hybrid_detail_blur.h"
#include "hybrid_detail_hp.h"
#include "hybrid_detail_motion.h"
#include "hybrid_detail_solve.h"
#include "hybrid_detail_stats.h"

namespace rawrcam::capture::multiframe::hybrid_detail {
namespace {
void check(VkResult result, const char* operation) {
    if (result != VK_SUCCESS) throw std::runtime_error(std::string(operation) + " VkResult=" + std::to_string(result));
}

constexpr std::uint32_t kTile = 16;
constexpr std::uint32_t kHistogramBins = 512;
// Two 512-bin uint histograms share one storage buffer.
constexpr VkDeviceSize kHistogramBytes = 2 * kHistogramBins * sizeof(std::uint32_t);
// A 50 MP strip is 8160 * rows * 2 B: 512 rows is ~8 MB, small next to the
// 100 MB result while keeping the run to a dozen submissions instead of a
// hundred (each one costs a host round trip on Adreno).
constexpr std::uint32_t kStripRows = 512;
constexpr float kHpLogMin = -40.0f;
constexpr float kHpLogSpan = 40.0f;

double wallMs(std::chrono::steady_clock::time_point begin) {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - begin).count();
}
}  // namespace

// Mirrors the push_constant block in hybrid_detail_common.glsl exactly.
namespace {
struct PushLayout {
    std::uint32_t baseW;
    std::uint32_t baseH;
    std::uint32_t mergedW;
    std::uint32_t mergedH;
    std::uint32_t cfa;
    std::uint32_t stripY0;
    std::uint32_t stripRows;
    std::uint32_t mode;
    std::uint32_t flags;
    float black[4];
    float white;
    float codeScale;
    float floorValue;
    float tau;
    float gain;
    float alphaPower;
    float denoiseRange;
    float sigma;
};
static_assert(sizeof(PushLayout) == 84, "push block must match hybrid_detail_common.glsl");
static_assert(offsetof(PushLayout, black) == 36, "black must follow the 9 uints unpadded");
static_assert(offsetof(PushLayout, sigma) == 80, "scalar tail must stay tightly packed");
static_assert(sizeof(PushLayout) <= 128, "push block exceeds the guaranteed limit");
}  // namespace

struct HybridDetailGpu::Push : PushLayout {};

HybridDetailGpu::~HybridDetailGpu() { reset(); }

std::uint32_t HybridDetailGpu::memoryType(std::uint32_t bits, VkMemoryPropertyFlags flags) const {
    VkPhysicalDeviceMemoryProperties properties{};
    vkGetPhysicalDeviceMemoryProperties(physical_, &properties);
    for (std::uint32_t i = 0; i < properties.memoryTypeCount; ++i) {
        if ((bits & (1u << i)) && (properties.memoryTypes[i].propertyFlags & flags) == flags) return i;
    }
    throw std::runtime_error("hybrid detail: no matching memory type");
}

void HybridDetailGpu::initialize(VkPhysicalDevice physical, VkDevice device, std::uint32_t queueFamily, Submit submit) {
    reset();
    if (!physical || !device || !submit) throw std::invalid_argument("hybrid detail: invalid initialize");
    physical_ = physical;
    device_ = device;
    queueFamily_ = queueFamily;
    submit_ = std::move(submit);

    // 0..5 storage images, 6..8 storage buffers (histograms, support), 9 the SupportInfo uniform block, 10 the solve
    // scratch image.
    VkDescriptorSetLayoutBinding bindings[11]{};
    for (std::uint32_t i = 0; i < 11; ++i) {
        bindings[i].binding = i;
        bindings[i].descriptorType = i == 9   ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER
                                     : i >= 6 && i <= 8 ? VK_DESCRIPTOR_TYPE_STORAGE_BUFFER
                                                        : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        bindings[i].descriptorCount = 1;
        bindings[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    }
    VkDescriptorSetLayoutCreateInfo layoutInfo{};
    layoutInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    layoutInfo.bindingCount = 11;
    layoutInfo.pBindings = bindings;
    check(vkCreateDescriptorSetLayout(device_, &layoutInfo, nullptr, &descriptorLayout_), "hybrid detail descriptor layout");

    VkPushConstantRange pushRange{};
    pushRange.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    pushRange.size = sizeof(Push);
    VkPipelineLayoutCreateInfo pipelineLayoutInfo{};
    pipelineLayoutInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    pipelineLayoutInfo.setLayoutCount = 1;
    pipelineLayoutInfo.pSetLayouts = &descriptorLayout_;
    pipelineLayoutInfo.pushConstantRangeCount = 1;
    pipelineLayoutInfo.pPushConstantRanges = &pushRange;
    check(vkCreatePipelineLayout(device_, &pipelineLayoutInfo, nullptr, &pipelineLayout_),
          "hybrid detail pipeline layout");

    const auto makePipeline = [&](const unsigned char* spv, std::size_t bytes, VkPipeline* out) {
        VkShaderModuleCreateInfo moduleInfo{};
        moduleInfo.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
        moduleInfo.codeSize = bytes;
        moduleInfo.pCode = reinterpret_cast<const std::uint32_t*>(spv);
        VkShaderModule module = VK_NULL_HANDLE;
        check(vkCreateShaderModule(device_, &moduleInfo, nullptr, &module), "hybrid detail shader module");
        VkPipelineShaderStageCreateInfo stage{};
        stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        stage.module = module;
        stage.pName = "main";
        VkComputePipelineCreateInfo info{};
        info.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
        info.stage = stage;
        info.layout = pipelineLayout_;
        const VkResult result = vkCreateComputePipelines(device_, VK_NULL_HANDLE, 1, &info, nullptr, out);
        vkDestroyShaderModule(device_, module, nullptr);
        check(result, "hybrid detail compute pipeline");
    };
    makePipeline(hybrid_detail_motion_spv, hybrid_detail_motion_spv_size, &motionPipeline_);
    makePipeline(hybrid_detail_blur_spv, hybrid_detail_blur_spv_size, &blurPipeline_);
    makePipeline(hybrid_detail_hp_spv, hybrid_detail_hp_spv_size, &hpPipeline_);
    makePipeline(hybrid_detail_stats_spv, hybrid_detail_stats_spv_size, &statsPipeline_);
    makePipeline(hybrid_detail_apply_spv, hybrid_detail_apply_spv_size, &applyPipeline_);
    makePipeline(hybrid_detail_solve_spv, hybrid_detail_solve_spv_size, &solvePipeline_);

    VkDescriptorPoolSize poolSizes[] = {{VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 7},
                                        {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 3},
                                        {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1}};
    VkDescriptorPoolCreateInfo poolInfo{};
    poolInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    poolInfo.maxSets = 1;
    poolInfo.poolSizeCount = 3;
    poolInfo.pPoolSizes = poolSizes;
    check(vkCreateDescriptorPool(device_, &poolInfo, nullptr, &descriptorPool_), "hybrid detail descriptor pool");
    VkDescriptorSetAllocateInfo setInfo{};
    setInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    setInfo.descriptorPool = descriptorPool_;
    setInfo.descriptorSetCount = 1;
    setInfo.pSetLayouts = &descriptorLayout_;
    check(vkAllocateDescriptorSets(device_, &setInfo, &descriptorSet_), "hybrid detail descriptor set");

    VkCommandPoolCreateInfo commandPoolInfo{};
    commandPoolInfo.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    commandPoolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    commandPoolInfo.queueFamilyIndex = queueFamily_;
    check(vkCreateCommandPool(device_, &commandPoolInfo, nullptr, &commandPool_), "hybrid detail command pool");
    VkCommandBufferAllocateInfo commandInfo{};
    commandInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    commandInfo.commandPool = commandPool_;
    commandInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    commandInfo.commandBufferCount = 1;
    check(vkAllocateCommandBuffers(device_, &commandInfo, &command_), "hybrid detail command buffer");
    VkFenceCreateInfo fenceInfo{};
    fenceInfo.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    fenceInfo.flags = VK_FENCE_CREATE_SIGNALED_BIT;
    check(vkCreateFence(device_, &fenceInfo, nullptr, &fence_), "hybrid detail fence");

    VkBufferCreateInfo histInfo{};
    histInfo.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    histInfo.size = kHistogramBytes;
    histInfo.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    histInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    check(vkCreateBuffer(device_, &histInfo, nullptr, &histograms_), "hybrid detail histogram buffer");
    VkMemoryRequirements histRequirements{};
    vkGetBufferMemoryRequirements(device_, histograms_, &histRequirements);
    VkMemoryAllocateInfo histAllocation{};
    histAllocation.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    histAllocation.allocationSize = histRequirements.size;
    histAllocation.memoryTypeIndex =
        memoryType(histRequirements.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    check(vkAllocateMemory(device_, &histAllocation, nullptr, &histogramsMemory_), "hybrid detail histogram memory");
    check(vkBindBufferMemory(device_, histograms_, histogramsMemory_, 0), "hybrid detail histogram bind");
    check(vkMapMemory(device_, histogramsMemory_, 0, kHistogramBytes, 0, &histogramsMapped_), "hybrid detail histogram map");
    histogramsBytes_ = kHistogramBytes;

    // Binding 9: SupportInfo. Always present so the descriptor is valid; zeros mean "no support data", which disables the
    // limiter in the shader.
    VkBufferCreateInfo infoCreate{};
    infoCreate.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    infoCreate.size = sizeof(SupportInfoBlock);
    infoCreate.usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT;
    infoCreate.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    check(vkCreateBuffer(device_, &infoCreate, nullptr, &supportInfo_), "hybrid detail support info buffer");
    VkMemoryRequirements infoReq{};
    vkGetBufferMemoryRequirements(device_, supportInfo_, &infoReq);
    VkMemoryAllocateInfo infoAlloc{};
    infoAlloc.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    infoAlloc.allocationSize = infoReq.size;
    infoAlloc.memoryTypeIndex =
        memoryType(infoReq.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    check(vkAllocateMemory(device_, &infoAlloc, nullptr, &supportInfoMemory_), "hybrid detail support info memory");
    check(vkBindBufferMemory(device_, supportInfo_, supportInfoMemory_, 0), "hybrid detail support info bind");
    check(vkMapMemory(device_, supportInfoMemory_, 0, sizeof(SupportInfoBlock), 0, &supportInfoMapped_),
          "hybrid detail support info map");
    std::memset(supportInfoMapped_, 0, sizeof(SupportInfoBlock));

    // Binding 8: a one-float placeholder so the descriptor is valid even when a run brings no support map.
    VkBufferCreateInfo supCreate{};
    supCreate.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    supCreate.size = sizeof(float);
    supCreate.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
    supCreate.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    check(vkCreateBuffer(device_, &supCreate, nullptr, &noSupportBuffer_), "hybrid detail no-support buffer");
    VkMemoryRequirements supReq{};
    vkGetBufferMemoryRequirements(device_, noSupportBuffer_, &supReq);
    VkMemoryAllocateInfo supAlloc{};
    supAlloc.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    supAlloc.allocationSize = supReq.size;
    supAlloc.memoryTypeIndex = memoryType(supReq.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    check(vkAllocateMemory(device_, &supAlloc, nullptr, &noSupportMemory_), "hybrid detail no-support memory");
    check(vkBindBufferMemory(device_, noSupportBuffer_, noSupportMemory_, 0), "hybrid detail no-support bind");
}

void HybridDetailGpu::ensureResources(const Params& params, std::uint32_t layers) {
    layers = std::max(1u, layers);
    const bool geometryChanged =
        params.baseWidth != baseWidth_ || params.baseHeight != baseHeight_ ||
        params.mergedWidth != mergedWidth_ || params.mergedHeight != mergedHeight_ || layers != layers_;
    if (!geometryChanged && staging_) return;
    releaseGeometry();
    baseWidth_ = params.baseWidth;
    baseHeight_ = params.baseHeight;
    mergedWidth_ = params.mergedWidth;
    mergedHeight_ = params.mergedHeight;
    layers_ = layers;
    stripRows_ = std::min<std::uint32_t>(kStripRows, baseHeight_);

    const auto createImage = [&](VkFormat format, std::uint32_t width, std::uint32_t height, std::uint32_t layers,
                                 VkImageUsageFlags usage, VkImage& image, VkDeviceMemory& memory, VkImageView& view) {
        VkImageCreateInfo info{};
        info.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        info.imageType = VK_IMAGE_TYPE_2D;
        info.format = format;
        info.extent = {width, height, 1};
        info.mipLevels = 1;
        info.arrayLayers = std::max(1u, layers);
        info.samples = VK_SAMPLE_COUNT_1_BIT;
        info.tiling = VK_IMAGE_TILING_OPTIMAL;
        info.usage = usage;
        info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        check(vkCreateImage(device_, &info, nullptr, &image), "hybrid detail create image");
        VkMemoryRequirements requirements{};
        vkGetImageMemoryRequirements(device_, image, &requirements);
        VkMemoryAllocateInfo allocation{};
        allocation.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        allocation.allocationSize = requirements.size;
        allocation.memoryTypeIndex = memoryType(requirements.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        check(vkAllocateMemory(device_, &allocation, nullptr, &memory), "hybrid detail allocate image memory");
        check(vkBindImageMemory(device_, image, memory, 0), "hybrid detail bind image memory");
        VkImageViewCreateInfo viewInfo{};
        viewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        viewInfo.image = image;
        viewInfo.viewType = layers > 1 ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D;
        viewInfo.format = format;
        viewInfo.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        viewInfo.subresourceRange.levelCount = 1;
        viewInfo.subresourceRange.layerCount = std::max(1u, layers);
        check(vkCreateImageView(device_, &viewInfo, nullptr, &view), "hybrid detail create image view");
    };

    const VkImageUsageFlags storage = VK_IMAGE_USAGE_STORAGE_BIT;
    // The full-size frames are one array layer each; the shaders read them as uimage2DArray.
    createImage(VK_FORMAT_R16_UINT, baseWidth_, baseHeight_, layers_, storage | VK_IMAGE_USAGE_TRANSFER_DST_BIT, base_,
                baseMemory_, baseView_);
    createImage(VK_FORMAT_R16_SFLOAT, baseWidth_, baseHeight_, 1u, storage, hp_, hpMemory_, hpView_);
    createImage(VK_FORMAT_R16_SFLOAT, baseWidth_, baseHeight_, 1u, storage, solveScratch_, solveScratchMemory_,
                solveScratchView_);
    const std::uint32_t cellWidth = mergedWidth_ / 2, cellHeight = mergedHeight_ / 2;
    createImage(VK_FORMAT_R16_SFLOAT, cellWidth, cellHeight, 1u, storage, motionA_, motionAMemory_, motionAView_);
    createImage(VK_FORMAT_R16_SFLOAT, cellWidth, cellHeight, 1u, storage, motionB_, motionBMemory_, motionBView_);
    createImage(VK_FORMAT_R16_UINT, baseWidth_, stripRows_, 1u, storage | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, out_,
                outMemory_, outView_);

    const auto createBuffer = [&](VkDeviceSize bytes, VkBufferUsageFlags usage, VkMemoryPropertyFlags flags,
                                  VkBuffer& buffer, VkDeviceMemory& memory, void** mapped) {
        VkBufferCreateInfo info{};
        info.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        info.size = bytes;
        info.usage = usage;
        info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        check(vkCreateBuffer(device_, &info, nullptr, &buffer), "hybrid detail create buffer");
        VkMemoryRequirements requirements{};
        vkGetBufferMemoryRequirements(device_, buffer, &requirements);
        VkMemoryAllocateInfo allocation{};
        allocation.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        allocation.allocationSize = requirements.size;
        allocation.memoryTypeIndex = memoryType(requirements.memoryTypeBits, flags);
        check(vkAllocateMemory(device_, &allocation, nullptr, &memory), "hybrid detail allocate buffer memory");
        check(vkBindBufferMemory(device_, buffer, memory, 0), "hybrid detail bind buffer memory");
        if (mapped) check(vkMapMemory(device_, memory, 0, bytes, 0, mapped), "hybrid detail map buffer");
    };
    stagingBytes_ = VkDeviceSize(baseWidth_) * baseHeight_ * sizeof(std::uint16_t) * layers_;
    createBuffer(stagingBytes_, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                 VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, staging_,
                 stagingMemory_, &stagingMapped_);
    outReadbackBytes_ = VkDeviceSize(baseWidth_) * stripRows_ * sizeof(std::uint16_t);
    createBuffer(outReadbackBytes_, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                 VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, outReadback_,
                 outReadbackMemory_, &outReadbackMapped_);
}

void HybridDetailGpu::uploadSupport(const Params& params, std::uint32_t frameCount) {
    const bool has = params.support && params.supportWidth && params.supportHeight && params.supportFull > 0.0f;
    if (has) {
        const VkDeviceSize bytes = VkDeviceSize(params.supportWidth) * params.supportHeight * sizeof(float);
        if (!supportBuffer_ || supportBytes_ < bytes) {
            if (supportMapped_) vkUnmapMemory(device_, supportMemory_);
            supportMapped_ = nullptr;
            if (supportBuffer_) vkDestroyBuffer(device_, supportBuffer_, nullptr);
            supportBuffer_ = VK_NULL_HANDLE;
            if (supportMemory_) vkFreeMemory(device_, supportMemory_, nullptr);
            supportMemory_ = VK_NULL_HANDLE;
            VkBufferCreateInfo info{};
            info.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
            info.size = bytes;
            info.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
            info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
            check(vkCreateBuffer(device_, &info, nullptr, &supportBuffer_), "hybrid detail support buffer");
            VkMemoryRequirements req{};
            vkGetBufferMemoryRequirements(device_, supportBuffer_, &req);
            VkMemoryAllocateInfo alloc{};
            alloc.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
            alloc.allocationSize = req.size;
            alloc.memoryTypeIndex = memoryType(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                                                      VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
            check(vkAllocateMemory(device_, &alloc, nullptr, &supportMemory_), "hybrid detail support memory");
            check(vkBindBufferMemory(device_, supportBuffer_, supportMemory_, 0), "hybrid detail support bind");
            check(vkMapMemory(device_, supportMemory_, 0, bytes, 0, &supportMapped_), "hybrid detail support map");
            supportBytes_ = bytes;
        }
        std::memcpy(supportMapped_, params.support, static_cast<std::size_t>(bytes));
        supportWidth_ = params.supportWidth;
        supportHeight_ = params.supportHeight;
    } else {
        supportWidth_ = 0;
        supportHeight_ = 0;
    }
    if (supportInfoMapped_) {
        auto* block = static_cast<SupportInfoBlock*>(supportInfoMapped_);
        block->supportW = supportWidth_;
        block->supportH = supportHeight_;
        block->supportFull = has ? params.supportFull : 1.0f;
        block->boundRel = params.stepBoundRel;
        block->noiseSd = params.noiseSd;
        block->frameCount = std::max(1u, frameCount);
        block->frameInv = 1.0f / float(std::max(1u, frameCount));
        block->fitLambda = params.fitLambda;
        block->fitOmega = params.fitOmega;
        block->fitDelta = params.fitDelta;
        block->firstPass = 0u;
        block->residualGain = params.residualGain;
    }
}

void HybridDetailGpu::uploadFrames(const std::vector<FrameRef>& frames) {
    const VkDeviceSize layerBytes = VkDeviceSize(baseWidth_) * baseHeight_ * sizeof(std::uint16_t);
    const std::uint32_t layers = std::max(1u, std::min<std::uint32_t>(layers_, std::uint32_t(frames.size())));
    auto* base = static_cast<std::uint8_t*>(stagingMapped_);
    for (std::uint32_t layer = 0; layer < layers; ++layer)
        std::memcpy(base + layerBytes * layer, frames[layer].packed, static_cast<std::size_t>(layerBytes));
    transition(base_, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT,
               VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, true);
    VkBufferImageCopy copy{};
    copy.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    copy.imageSubresource.layerCount = 1;
    copy.imageExtent = {baseWidth_, baseHeight_, 1};
    for (std::uint32_t layer = 0; layer < layers; ++layer) {
        copy.bufferOffset = layerBytes * layer;
        copy.imageSubresource.baseArrayLayer = layer;
        vkCmdCopyBufferToImage(command_, staging_, base_, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
    }
    transition(base_, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL, VK_ACCESS_TRANSFER_WRITE_BIT,
               VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, false);
}

void HybridDetailGpu::bindDescriptors(VkImageView mergedView) {
    VkDescriptorImageInfo mergedInfo{};
    mergedInfo.imageView = mergedView;
    mergedInfo.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
    VkDescriptorImageInfo baseInfo{};
    baseInfo.imageView = baseView_;
    baseInfo.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
    VkDescriptorImageInfo hpInfo{};
    hpInfo.imageView = hpView_;
    hpInfo.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
    VkDescriptorImageInfo motionAInfo{};
    motionAInfo.imageView = motionAView_;
    motionAInfo.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
    VkDescriptorImageInfo motionBInfo{};
    motionBInfo.imageView = motionBView_;
    motionBInfo.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
    VkDescriptorImageInfo outInfo{};
    outInfo.imageView = outView_;
    outInfo.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
    VkDescriptorImageInfo solveInfo{};
    solveInfo.imageView = solveScratchView_;
    solveInfo.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
    VkDescriptorBufferInfo hist0{};
    hist0.buffer = histograms_;
    hist0.offset = 0;
    hist0.range = kHistogramBins * sizeof(std::uint32_t);
    VkDescriptorBufferInfo hist1 = hist0;
    hist1.offset = kHistogramBins * sizeof(std::uint32_t);
    // Binding 8 (support map) and 9 (its geometry + step limiter). The geometry comes from supportWidth_/Height_, which
    // uploadSupport writes before this runs; deriving it from the params here made the range depend on state written later.
    VkDescriptorBufferInfo support{};
    support.buffer = (supportWidth_ && supportHeight_) ? supportBuffer_ : noSupportBuffer_;
    support.offset = 0;
    support.range =
        (supportWidth_ && supportHeight_) ? VkDeviceSize(supportWidth_) * supportHeight_ * sizeof(float) : sizeof(float);
    VkDescriptorBufferInfo info{};
    info.buffer = supportInfo_;
    info.offset = 0;
    info.range = sizeof(SupportInfoBlock);

    VkWriteDescriptorSet writes[11]{};
    const VkDescriptorImageInfo* images[6] = {&mergedInfo, &baseInfo, &hpInfo, &motionAInfo, &motionBInfo, &outInfo};
    for (std::uint32_t i = 0; i < 6; ++i) {
        writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[i].dstSet = descriptorSet_;
        writes[i].dstBinding = i;
        writes[i].descriptorCount = 1;
        writes[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        writes[i].pImageInfo = images[i];
    }
    for (std::uint32_t i = 6; i < 8; ++i) {
        writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[i].dstSet = descriptorSet_;
        writes[i].dstBinding = i;
        writes[i].descriptorCount = 1;
        writes[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        writes[i].pBufferInfo = i == 6 ? &hist0 : &hist1;
    }
    writes[8].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    writes[8].dstSet = descriptorSet_;
    writes[8].dstBinding = 8;
    writes[8].descriptorCount = 1;
    writes[8].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    writes[8].pBufferInfo = &support;
    writes[9].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    writes[9].dstSet = descriptorSet_;
    writes[9].dstBinding = 9;
    writes[9].descriptorCount = 1;
    writes[9].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
    writes[9].pBufferInfo = &info;
    writes[10].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    writes[10].dstSet = descriptorSet_;
    writes[10].dstBinding = 10;
    writes[10].descriptorCount = 1;
    writes[10].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    writes[10].pImageInfo = &solveInfo;
    vkUpdateDescriptorSets(device_, 11, writes, 0, nullptr);
}

void HybridDetailGpu::releasePipeline() noexcept {
    const auto destroyPipeline = [&](VkPipeline& pipeline) {
        if (pipeline) vkDestroyPipeline(device_, pipeline, nullptr);
        pipeline = VK_NULL_HANDLE;
    };
    destroyPipeline(motionPipeline_);
    destroyPipeline(blurPipeline_);
    destroyPipeline(hpPipeline_);
    destroyPipeline(statsPipeline_);
    destroyPipeline(applyPipeline_);
    destroyPipeline(solvePipeline_);
    if (descriptorPool_) vkDestroyDescriptorPool(device_, descriptorPool_, nullptr);
    descriptorPool_ = VK_NULL_HANDLE;
    descriptorSet_ = VK_NULL_HANDLE;
    if (pipelineLayout_) vkDestroyPipelineLayout(device_, pipelineLayout_, nullptr);
    pipelineLayout_ = VK_NULL_HANDLE;
    if (descriptorLayout_) vkDestroyDescriptorSetLayout(device_, descriptorLayout_, nullptr);
    descriptorLayout_ = VK_NULL_HANDLE;
    if (command_) vkFreeCommandBuffers(device_, commandPool_, 1, &command_);
    command_ = VK_NULL_HANDLE;
    if (commandPool_) vkDestroyCommandPool(device_, commandPool_, nullptr);
    commandPool_ = VK_NULL_HANDLE;
    if (fence_) vkDestroyFence(device_, fence_, nullptr);
    fence_ = VK_NULL_HANDLE;
    if (histogramsMapped_) vkUnmapMemory(device_, histogramsMemory_);
    histogramsMapped_ = nullptr;
    if (histograms_) vkDestroyBuffer(device_, histograms_, nullptr);
    histograms_ = VK_NULL_HANDLE;
    if (histogramsMemory_) vkFreeMemory(device_, histogramsMemory_, nullptr);
    histogramsMemory_ = VK_NULL_HANDLE;
    histogramsBytes_ = 0;
    if (supportInfoMapped_) vkUnmapMemory(device_, supportInfoMemory_);
    supportInfoMapped_ = nullptr;
    if (supportInfo_) vkDestroyBuffer(device_, supportInfo_, nullptr);
    supportInfo_ = VK_NULL_HANDLE;
    if (supportInfoMemory_) vkFreeMemory(device_, supportInfoMemory_, nullptr);
    supportInfoMemory_ = VK_NULL_HANDLE;
    if (supportMapped_) vkUnmapMemory(device_, supportMemory_);
    supportMapped_ = nullptr;
    if (supportBuffer_) vkDestroyBuffer(device_, supportBuffer_, nullptr);
    supportBuffer_ = VK_NULL_HANDLE;
    if (supportMemory_) vkFreeMemory(device_, supportMemory_, nullptr);
    supportMemory_ = VK_NULL_HANDLE;
    supportBytes_ = 0;
    supportWidth_ = supportHeight_ = 0;
    if (noSupportBuffer_) vkDestroyBuffer(device_, noSupportBuffer_, nullptr);
    noSupportBuffer_ = VK_NULL_HANDLE;
    if (noSupportMemory_) vkFreeMemory(device_, noSupportMemory_, nullptr);
    noSupportMemory_ = VK_NULL_HANDLE;
}

void HybridDetailGpu::releaseGeometry() noexcept {
    if (baseView_) vkDestroyImageView(device_, baseView_, nullptr);
    baseView_ = VK_NULL_HANDLE;
    if (base_) vkDestroyImage(device_, base_, nullptr);
    base_ = VK_NULL_HANDLE;
    if (baseMemory_) vkFreeMemory(device_, baseMemory_, nullptr);
    baseMemory_ = VK_NULL_HANDLE;
    for (auto* pair : {&hpView_, &solveScratchView_, &motionAView_, &motionBView_, &outView_}) {
        if (*pair) vkDestroyImageView(device_, *pair, nullptr);
        *pair = VK_NULL_HANDLE;
    }
    for (auto* pair : {&hp_, &solveScratch_, &motionA_, &motionB_, &out_}) {
        if (*pair) vkDestroyImage(device_, *pair, nullptr);
        *pair = VK_NULL_HANDLE;
    }
    for (auto* pair : {&hpMemory_, &solveScratchMemory_, &motionAMemory_, &motionBMemory_, &outMemory_}) {
        if (*pair) vkFreeMemory(device_, *pair, nullptr);
        *pair = VK_NULL_HANDLE;
    }
    if (stagingMapped_) vkUnmapMemory(device_, stagingMemory_);
    stagingMapped_ = nullptr;
    if (staging_) vkDestroyBuffer(device_, staging_, nullptr);
    staging_ = VK_NULL_HANDLE;
    if (stagingMemory_) vkFreeMemory(device_, stagingMemory_, nullptr);
    stagingMemory_ = VK_NULL_HANDLE;
    stagingBytes_ = 0;
    if (outReadbackMapped_) vkUnmapMemory(device_, outReadbackMemory_);
    outReadbackMapped_ = nullptr;
    if (outReadback_) vkDestroyBuffer(device_, outReadback_, nullptr);
    outReadback_ = VK_NULL_HANDLE;
    if (outReadbackMemory_) vkFreeMemory(device_, outReadbackMemory_, nullptr);
    outReadbackMemory_ = VK_NULL_HANDLE;
    outReadbackBytes_ = 0;
    baseWidth_ = baseHeight_ = mergedWidth_ = mergedHeight_ = 0;
    descriptorWidth_ = descriptorHeight_ = 0;
}

void HybridDetailGpu::reset() noexcept {
    if (!device_) return;
    releaseGeometry();
    releasePipeline();
    device_ = VK_NULL_HANDLE;
    physical_ = VK_NULL_HANDLE;
    submit_ = {};
}

void HybridDetailGpu::transition(VkImage image, VkImageLayout oldLayout, VkImageLayout newLayout, VkAccessFlags src,
                                 VkAccessFlags dst, VkPipelineStageFlags srcStage, VkPipelineStageFlags dstStage,
                                 bool init) {
    VkImageMemoryBarrier barrier{};
    barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    barrier.srcAccessMask = src;
    barrier.dstAccessMask = dst;
    barrier.oldLayout = init ? VK_IMAGE_LAYOUT_UNDEFINED : oldLayout;
    barrier.newLayout = newLayout;
    barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = image;
    barrier.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    barrier.subresourceRange.levelCount = 1;
    barrier.subresourceRange.layerCount = 1;
    vkCmdPipelineBarrier(command_, srcStage, dstStage, 0, 0, nullptr, 0, nullptr, 1, &barrier);
}

void HybridDetailGpu::beginCommand() {
    check(vkResetCommandBuffer(command_, 0), "hybrid detail reset command");
    VkCommandBufferBeginInfo beginInfo{};
    beginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    check(vkBeginCommandBuffer(command_, &beginInfo), "hybrid detail begin command");
}

void HybridDetailGpu::submitAndWait() {
    check(vkEndCommandBuffer(command_), "hybrid detail end command");
    check(vkResetFences(device_, 1, &fence_), "hybrid detail reset fence");
    VkSubmitInfo submitInfo{};
    submitInfo.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    submitInfo.commandBufferCount = 1;
    submitInfo.pCommandBuffers = &command_;
    submit_(submitInfo, fence_);
    check(vkWaitForFences(device_, 1, &fence_, VK_TRUE, UINT64_MAX), "hybrid detail fence");
}

void HybridDetailGpu::dispatch(VkPipeline pipeline, std::uint32_t groupsX, std::uint32_t groupsY, const Push& push) {
    vkCmdBindPipeline(command_, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
    vkCmdBindDescriptorSets(command_, VK_PIPELINE_BIND_POINT_COMPUTE, pipelineLayout_, 0, 1, &descriptorSet_, 0,
                            nullptr);
    vkCmdPushConstants(command_, pipelineLayout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(Push), &push);
    vkCmdDispatch(command_, groupsX, groupsY, 1);
}

void HybridDetailGpu::readHistograms(std::uint32_t* first, std::uint32_t* second) {
    const auto* bins = static_cast<const std::uint32_t*>(histogramsMapped_);
    std::memcpy(first, bins, kHistogramBins * sizeof(std::uint32_t));
    if (second) std::memcpy(second, bins + kHistogramBins, kHistogramBins * sizeof(std::uint32_t));
}

void HybridDetailGpu::clearHistograms() {
    VkBufferMemoryBarrier barrier{};
    barrier.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
    barrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_HOST_READ_BIT;
    barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.buffer = histograms_;
    barrier.size = histogramsBytes_;
    vkCmdPipelineBarrier(command_, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_HOST_BIT,
                         VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 1, &barrier, 0, nullptr);
    vkCmdFillBuffer(command_, histograms_, 0, histogramsBytes_, 0u);
    barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
    vkCmdPipelineBarrier(command_, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0,
                         nullptr, 1, &barrier, 0, nullptr);
}

std::uint32_t HybridDetailGpu::histogramPercentile(const std::uint32_t* bins, float fraction) {
    std::uint64_t total = 0;
    for (std::uint32_t i = 0; i < kHistogramBins; ++i) total += bins[i];
    if (total == 0) return 0;
    const auto target = static_cast<std::uint64_t>(double(total) * double(fraction));
    std::uint64_t running = 0;
    for (std::uint32_t i = 0; i < kHistogramBins; ++i) {
        running += bins[i];
        if (running > target) return i;
    }
    return kHistogramBins - 1;
}

float HybridDetailGpu::meanOf(const std::uint32_t* bins) {
    std::uint64_t total = 0;
    std::uint64_t weighted = 0;
    for (std::uint32_t i = 0; i < kHistogramBins; ++i) {
        total += bins[i];
        weighted += std::uint64_t(bins[i]) * i;
    }
    if (total == 0) return 0.0f;
    return ((float(weighted) / float(total)) + 0.5f) / float(kHistogramBins);
}

void HybridDetailGpu::logStats(const Stats& stats) {
    LOGI("HYBRID_DETAIL alpha mean=%.3f p10=%.3f p90=%.3f hpMedian=%.3e tau=%.4f motionMean=%.4f", stats.alphaMean,
         stats.alphaP10, stats.alphaP90, stats.hpMedian, stats.motionTau, stats.motionMean);
    LOGI("HYBRID_DETAIL ms motion+hp+blur=%.1f stats=%.1f apply=%.1f", stats.motionMs, stats.statsMs,
         stats.applyMs);
}

bool HybridDetailGpu::run(const std::vector<FrameRef>& frames, const Params& params, VkImage merged,
                          VkImageView mergedView, Result* result) {
    if (frames.empty() || !frames.front().packed || !result || merged == VK_NULL_HANDLE ||
        mergedView == VK_NULL_HANDLE)
        return false;
    if (params.baseWidth == 0 || params.baseHeight == 0 || params.mergedWidth == 0 || params.mergedHeight == 0)
        return false;
    if (params.mergedWidth * 2 != params.baseWidth || params.mergedHeight * 2 != params.baseHeight) {
        LOGE("HYBRID_DETAIL geometry %ux%u is not a 2x bin of %ux%u", params.mergedWidth, params.mergedHeight,
             params.baseWidth, params.baseHeight);
        return false;
    }
    if (params.cfa > 3) return false;

    try {
        const std::uint32_t layerCount = std::uint32_t(frames.size());
        ensureResources(params, layerCount);
        const std::uint32_t cellWidth = mergedWidth_ / 2, cellHeight = mergedHeight_ / 2;
        const std::uint32_t groupsCellX = (cellWidth + kTile - 1) / kTile;
        const std::uint32_t groupsCellY = (cellHeight + kTile - 1) / kTile;
        const std::uint32_t groupsBaseX = (baseWidth_ + kTile - 1) / kTile;
        const std::uint32_t groupsBaseY = (baseHeight_ + kTile - 1) / kTile;

        Push push{};
        push.baseW = baseWidth_;
        push.baseH = baseHeight_;
        push.mergedW = mergedWidth_;
        push.mergedH = mergedHeight_;
        push.cfa = params.cfa;
        for (std::uint32_t i = 0; i < 4; ++i) push.black[i] = params.blackByPhase[i];
        push.white = params.whiteLevel;
        push.codeScale = params.codeScale;
        push.alphaPower = params.alphaPower;
        push.denoiseRange = params.denoiseRange;
        push.sigma = params.sigma;
        push.flags = params.denoiseBase ? 1u : 0u;
        // Support, the step limiter and the frame count go to the SupportInfo block, never the push block.
        uploadSupport(params, layerCount);

        Stats stats{};
        const auto begin = std::chrono::steady_clock::now();

        // Pass 1: build the detail target b (aligned full-res luma - merged luma) and the motion gate, then solve b into
        // the detail field z with over-relaxed Jacobi steps. Everything stays on device; only the histograms come back.
        beginCommand();
        uploadFrames(frames);
        bindDescriptors(mergedView);
        transition(hp_, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, 0, VK_ACCESS_SHADER_WRITE_BIT,
                   VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, true);
        transition(solveScratch_, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, 0, VK_ACCESS_SHADER_WRITE_BIT,
                   VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, true);
        transition(motionA_, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, 0, VK_ACCESS_SHADER_WRITE_BIT,
                   VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, true);
        transition(motionB_, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, 0, VK_ACCESS_SHADER_WRITE_BIT,
                   VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, true);

        dispatch(motionPipeline_, groupsCellX, groupsCellY, push);
        barrier(VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, motionA_);
        dispatch(hpPipeline_, groupsBaseX, groupsBaseY, push);
        barrier(VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT,
                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, hp_);

        // Blur the motion map: horizontal into motionB, vertical back into motionA.
        Push blurred = push;
        blurred.mode = 0;
        dispatch(blurPipeline_, groupsCellX, groupsCellY, blurred);
        barrier(VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT,
                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, motionB_);
        blurred.mode = 1;
        dispatch(blurPipeline_, groupsCellX, groupsCellY, blurred);
        barrier(VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, motionA_);
        submitAndWait();

        // Solve z: two over-relaxed Jacobi steps. The first starts from z = 0 and writes the scratch; the second reads the
        // scratch and writes the final field back into hp_, which the apply pass reads. firstPass rides the UBO, so the
        // two steps are separate submissions.
        const auto setFirstPass = [&](bool first) {
            if (supportInfoMapped_)
                static_cast<SupportInfoBlock*>(supportInfoMapped_)->firstPass = first ? 1u : 0u;
        };
        setFirstPass(true);
        beginCommand();
        bindDescriptors(mergedView);
        dispatch(solvePipeline_, groupsBaseX, groupsBaseY, push);
        submitAndWait();
        setFirstPass(false);
        beginCommand();
        bindDescriptors(mergedView);
        dispatch(solvePipeline_, groupsBaseX, groupsBaseY, push);
        submitAndWait();
        if (const char* v = std::getenv("RAWR_HYBRID_ZDUMP"); v && v[0] != '0') dumpZDiagnostics();

        // Statistics on the solved field (floor and tau calibrate the alpha gate).
        Push measured = push;
        measured.mode = 0;
        beginCommand();
        bindDescriptors(mergedView);
        clearHistograms();
        dispatch(statsPipeline_, groupsBaseX, groupsBaseY, measured);
        hostVisibleBarrier();
        submitAndWait();

        std::uint32_t hpBins[kHistogramBins];
        std::uint32_t motionBins[kHistogramBins];
        readHistograms(hpBins, motionBins);
        const std::uint32_t hpIndex = histogramPercentile(hpBins, 0.5f);
        const std::uint32_t motionIndex = histogramPercentile(motionBins, params.motionPercentile);
        stats.hpMedian = std::exp2(kHpLogMin + kHpLogSpan * (float(hpIndex) + 0.5f) / float(kHistogramBins));
        stats.motionTau = 0.25f * (float(motionIndex) + 0.5f) / float(kHistogramBins) + 1.0e-4f;
        // The motion histogram is linear over 0..0.25, so its mean is a plain
        // weighted average of the bin indices.
        stats.motionMean = 0.25f * meanOf(motionBins);
        const float floorValue = std::max(params.floorFactor * stats.hpMedian, 1.0e-12f);
        stats.floorValue = floorValue;
        stats.motionMs = wallMs(begin);

        // Pass 2: alpha histogram with the calibrated floor/tau, for the logs.
        const auto statsBegin = std::chrono::steady_clock::now();
        Push alpha = push;
        alpha.mode = 1;
        alpha.floorValue = floorValue;
        alpha.tau = stats.motionTau;
        beginCommand();
        bindDescriptors(mergedView);
        clearHistograms();
        dispatch(statsPipeline_, groupsBaseX, groupsBaseY, alpha);
        hostVisibleBarrier();
        submitAndWait();
        std::uint32_t alphaBins[kHistogramBins];
        readHistograms(alphaBins, nullptr);
        const auto binValue = [](std::uint32_t index) { return (float(index) + 0.5f) / float(kHistogramBins); };
        stats.alphaMean = meanOf(alphaBins);
        stats.alphaP10 = binValue(histogramPercentile(alphaBins, 0.1f));
        stats.alphaP90 = binValue(histogramPercentile(alphaBins, 0.9f));
        stats.statsMs = wallMs(statsBegin);

        // Pass 3: the 50 MP output, one strip at a time, read back as we go so
        // only one strip image and one strip buffer exist.
        result->packed16.clear();
        result->packed16.resize(static_cast<std::size_t>(baseWidth_) * baseHeight_ * sizeof(std::uint16_t));
        const auto applyBegin = std::chrono::steady_clock::now();
        for (std::uint32_t y0 = 0; y0 < baseHeight_; y0 += stripRows_) {
            const std::uint32_t rows = std::min(stripRows_, baseHeight_ - y0);
            Push apply = push;
            apply.stripY0 = y0;
            apply.stripRows = rows;
            apply.floorValue = floorValue;
            apply.tau = stats.motionTau;
            beginCommand();
            bindDescriptors(mergedView);
            transition(out_, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, 0, VK_ACCESS_SHADER_WRITE_BIT,
                       VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, true);
            dispatch(applyPipeline_, (baseWidth_ + kTile - 1) / kTile, (rows + kTile - 1) / kTile, apply);
            readbackStrip(rows);
            submitAndWait();
            std::memcpy(result->packed16.data() + static_cast<std::size_t>(y0) * baseWidth_ * sizeof(std::uint16_t),
                        outReadbackMapped_, static_cast<std::size_t>(baseWidth_) * rows * sizeof(std::uint16_t));
        }
        stats.applyMs = wallMs(applyBegin);
        result->width = baseWidth_;
        result->height = baseHeight_;
        result->stats = stats;
        logStats(stats);
        return true;
    } catch (const std::exception& error) {
        LOGE("HYBRID_DETAIL_FAILED %s", error.what());
        releaseGeometry();
        return false;
    }
}

void HybridDetailGpu::dumpZDiagnostics() {
    // Read the top strip of z through the existing strip buffer and report its range, so a field that collapsed to zero
    // (or flipped sign) is visible without a separate readback path.
    const std::uint32_t rows = std::min<std::uint32_t>(stripRows_, baseHeight_);
    beginCommand();
    transition(hp_, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_SHADER_WRITE_BIT,
               VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, false);
    VkBufferImageCopy copy{};
    copy.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    copy.imageSubresource.layerCount = 1;
    copy.imageExtent = {baseWidth_, rows, 1};
    vkCmdCopyImageToBuffer(command_, hp_, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, outReadback_, 1, &copy);
    VkBufferMemoryBarrier host{};
    host.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
    host.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    host.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
    host.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    host.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    host.buffer = outReadback_;
    host.size = VK_WHOLE_SIZE;
    vkCmdPipelineBarrier(command_, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 0, nullptr, 1, &host,
                         0, nullptr);
    submitAndWait();
    transition(hp_, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL, VK_ACCESS_TRANSFER_READ_BIT,
               VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, false);

    // r16f: decode the halves on the host.
    const auto halfToFloat = [](std::uint16_t h) {
        const std::uint32_t sign = (h >> 15) & 1u, exp = (h >> 10) & 0x1fu, frac = h & 0x3ffu;
        if (exp == 0) return (sign ? -1.0f : 1.0f) * std::ldexp(float(frac), -24);
        if (exp == 31) return frac ? std::numeric_limits<float>::quiet_NaN() : (sign ? -INFINITY : INFINITY);
        return (sign ? -1.0f : 1.0f) * std::ldexp(float(1024 + frac), int(exp) - 25);
    };
    const auto* halves = static_cast<const std::uint16_t*>(outReadbackMapped_);
    const std::size_t count = std::size_t(baseWidth_) * rows;
    double sum = 0.0, absSum = 0.0;
    float lo = 0.0f, hi = 0.0f;
    std::size_t zeros = 0;
    for (std::size_t i = 0; i < count; ++i) {
        const float v = halfToFloat(halves[i]);
        if (!std::isfinite(v)) continue;
        if (i == 0 || v < lo) lo = v;
        if (i == 0 || v > hi) hi = v;
        sum += double(v);
        absSum += std::fabs(double(v));
        if (v == 0.0f) ++zeros;
    }
    LOGI("HYBRID_DETAIL_Z n=%zu mean=%.3e abs=%.3e min=%.3e max=%.3e zeros=%.1f%%", count,
         count ? sum / double(count) : 0.0, count ? absSum / double(count) : 0.0, lo, hi,
         count ? 100.0 * double(zeros) / double(count) : 0.0);
}

void HybridDetailGpu::readbackStrip(std::uint32_t rows) {
    VkImageMemoryBarrier toTransfer{};
    toTransfer.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    toTransfer.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    toTransfer.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    toTransfer.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
    toTransfer.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    toTransfer.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    toTransfer.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    toTransfer.image = out_;
    toTransfer.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    toTransfer.subresourceRange.levelCount = 1;
    toTransfer.subresourceRange.layerCount = 1;
    vkCmdPipelineBarrier(command_, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0,
                         nullptr, 0, nullptr, 1, &toTransfer);
    VkBufferImageCopy copy{};
    copy.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    copy.imageSubresource.layerCount = 1;
    copy.imageExtent = {baseWidth_, rows, 1};
    vkCmdCopyImageToBuffer(command_, out_, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, outReadback_, 1, &copy);
    VkBufferMemoryBarrier hostBarrier{};
    hostBarrier.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
    hostBarrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    hostBarrier.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
    hostBarrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    hostBarrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    hostBarrier.buffer = outReadback_;
    hostBarrier.size = outReadbackBytes_;
    vkCmdPipelineBarrier(command_, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 0, nullptr, 1,
                         &hostBarrier, 0, nullptr);
}

void HybridDetailGpu::barrier(VkAccessFlags src, VkAccessFlags dst, VkPipelineStageFlags srcStage,
                              VkPipelineStageFlags dstStage, VkImage image) {
    VkImageMemoryBarrier memoryBarrier{};
    memoryBarrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    memoryBarrier.srcAccessMask = src;
    memoryBarrier.dstAccessMask = dst;
    memoryBarrier.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
    memoryBarrier.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    memoryBarrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    memoryBarrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    memoryBarrier.image = image;
    memoryBarrier.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    memoryBarrier.subresourceRange.levelCount = 1;
    memoryBarrier.subresourceRange.layerCount = 1;
    vkCmdPipelineBarrier(command_, srcStage, dstStage, 0, 0, nullptr, 0, nullptr, 1, &memoryBarrier);
}

void HybridDetailGpu::hostVisibleBarrier() {
    VkBufferMemoryBarrier bufferBarrier{};
    bufferBarrier.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
    bufferBarrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    bufferBarrier.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
    bufferBarrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    bufferBarrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    bufferBarrier.buffer = histograms_;
    bufferBarrier.size = histogramsBytes_;
    vkCmdPipelineBarrier(command_, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 0, nullptr, 1,
                         &bufferBarrier, 0, nullptr);
}

}  // namespace rawrcam::capture::multiframe::hybrid_detail
