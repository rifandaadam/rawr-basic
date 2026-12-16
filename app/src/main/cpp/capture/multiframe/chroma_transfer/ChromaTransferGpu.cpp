#include "capture/multiframe/chroma_transfer/ChromaTransferGpu.h"

#include <chrono>
#include <cstring>
#include <stdexcept>
#include <string>

#include "chroma_transfer_apply.h"
#include "chroma_transfer_cell_donor.h"
#include "chroma_transfer_cell_full.h"
#include "chroma_transfer_fit.h"
#include "diagnostics/logging/NativeLog.h"

namespace rawrcam::capture::multiframe::chroma_transfer {
namespace {
constexpr std::uint32_t kLocal = 8;
constexpr std::uint32_t kPushBytes = 24;  // longest push block (cell_full / apply); the range covers all passes

void check(VkResult result, const char* operation) {
    if (result != VK_SUCCESS) throw std::runtime_error(std::string(operation) + " VkResult=" + std::to_string(result));
}

struct CellPush {
    std::uint32_t cellW;
    std::uint32_t cellH;
};
struct CellFullPush {
    std::uint32_t cellW;
    std::uint32_t cellH;
    std::uint32_t fullW;
    std::uint32_t fullH;
};
struct ApplyPush {
    std::uint32_t cellW;
    std::uint32_t cellH;
    std::uint32_t fullW;
    std::uint32_t fullH;
    std::uint32_t gate;  // 1: keep Merge A's own RGB where the donor support is ~0
    float gain;          // full-merge / donor exposure scale for the additive chroma
};
struct FitPush {
    std::uint32_t cellW;
    std::uint32_t cellH;
    float eps;
};

std::uint32_t groups(std::uint32_t extent) { return (extent + kLocal - 1) / kLocal; }
}  // namespace

ChromaTransferGpu::~ChromaTransferGpu() { reset(); }

std::uint32_t ChromaTransferGpu::memoryType(std::uint32_t bits, VkMemoryPropertyFlags flags) const {
    VkPhysicalDeviceMemoryProperties properties{};
    vkGetPhysicalDeviceMemoryProperties(physical_, &properties);
    for (std::uint32_t i = 0; i < properties.memoryTypeCount; ++i)
        if ((bits & (1u << i)) && (properties.memoryTypes[i].propertyFlags & flags) == flags) return i;
    throw std::runtime_error("chroma transfer: no matching memory type");
}

void ChromaTransferGpu::createImage(VkFormat format, std::uint32_t width, std::uint32_t height,
                                    VkImageUsageFlags usage, VkImage& image, VkDeviceMemory& memory,
                                    VkImageView& view) {
    VkImageCreateInfo info{};
    info.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    info.imageType = VK_IMAGE_TYPE_2D;
    info.format = format;
    info.extent = {width, height, 1};
    info.mipLevels = 1;
    info.arrayLayers = 1;
    info.samples = VK_SAMPLE_COUNT_1_BIT;
    info.tiling = VK_IMAGE_TILING_OPTIMAL;
    info.usage = usage;
    info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    check(vkCreateImage(device_, &info, nullptr, &image), "chroma transfer create image");
    VkMemoryRequirements requirements{};
    vkGetImageMemoryRequirements(device_, image, &requirements);
    VkMemoryAllocateInfo allocation{};
    allocation.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    allocation.allocationSize = requirements.size;
    allocation.memoryTypeIndex = memoryType(requirements.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    check(vkAllocateMemory(device_, &allocation, nullptr, &memory), "chroma transfer allocate image memory");
    check(vkBindImageMemory(device_, image, memory, 0), "chroma transfer bind image memory");
    VkImageViewCreateInfo viewInfo{};
    viewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    viewInfo.image = image;
    viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
    viewInfo.format = format;
    viewInfo.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    viewInfo.subresourceRange.levelCount = 1;
    viewInfo.subresourceRange.layerCount = 1;
    check(vkCreateImageView(device_, &viewInfo, nullptr, &view), "chroma transfer create image view");
}

void ChromaTransferGpu::destroyImage(VkImage& image, VkDeviceMemory& memory, VkImageView& view) noexcept {
    if (view) vkDestroyImageView(device_, view, nullptr);
    if (image) vkDestroyImage(device_, image, nullptr);
    if (memory) vkFreeMemory(device_, memory, nullptr);
    view = VK_NULL_HANDLE;
    image = VK_NULL_HANDLE;
    memory = VK_NULL_HANDLE;
}

void ChromaTransferGpu::initialize(VkPhysicalDevice physical, VkDevice device, std::uint32_t queueFamily,
                                   Submit submit) {
    reset();
    if (!physical || !device || !submit) throw std::invalid_argument("chroma transfer: invalid initialize");
    physical_ = physical;
    device_ = device;
    queueFamily_ = queueFamily;
    submit_ = std::move(submit);

    VkDescriptorSetLayoutBinding bindings[7]{};
    for (std::uint32_t i = 0; i < 7; ++i) {
        bindings[i].binding = i;
        bindings[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        bindings[i].descriptorCount = 1;
        bindings[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    }
    VkDescriptorSetLayoutCreateInfo layoutInfo{};
    layoutInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    layoutInfo.bindingCount = 7;
    layoutInfo.pBindings = bindings;
    check(vkCreateDescriptorSetLayout(device_, &layoutInfo, nullptr, &descriptorLayout_), "chroma transfer layout");

    VkPushConstantRange pushRange{};
    pushRange.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    pushRange.size = kPushBytes;
    VkPipelineLayoutCreateInfo pipelineLayoutInfo{};
    pipelineLayoutInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    pipelineLayoutInfo.setLayoutCount = 1;
    pipelineLayoutInfo.pSetLayouts = &descriptorLayout_;
    pipelineLayoutInfo.pushConstantRangeCount = 1;
    pipelineLayoutInfo.pPushConstantRanges = &pushRange;
    check(vkCreatePipelineLayout(device_, &pipelineLayoutInfo, nullptr, &pipelineLayout_),
          "chroma transfer pipeline layout");

    const auto makePipeline = [&](const unsigned char* spv, std::size_t bytes, VkPipeline* out) {
        VkShaderModuleCreateInfo moduleInfo{};
        moduleInfo.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
        moduleInfo.codeSize = bytes;
        moduleInfo.pCode = reinterpret_cast<const std::uint32_t*>(spv);
        VkShaderModule module = VK_NULL_HANDLE;
        check(vkCreateShaderModule(device_, &moduleInfo, nullptr, &module), "chroma transfer shader module");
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
        check(result, "chroma transfer compute pipeline");
    };
    makePipeline(chroma_transfer_cell_donor_spv, chroma_transfer_cell_donor_spv_size, &cellDonorPipeline_);
    makePipeline(chroma_transfer_cell_full_spv, chroma_transfer_cell_full_spv_size, &cellFullPipeline_);
    makePipeline(chroma_transfer_fit_spv, chroma_transfer_fit_spv_size, &fitPipeline_);
    makePipeline(chroma_transfer_apply_spv, chroma_transfer_apply_spv_size, &applyPipeline_);

    VkDescriptorPoolSize poolSizes[] = {{VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 7}};
    VkDescriptorPoolCreateInfo poolInfo{};
    poolInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    poolInfo.maxSets = 1;
    poolInfo.poolSizeCount = 1;
    poolInfo.pPoolSizes = poolSizes;
    check(vkCreateDescriptorPool(device_, &poolInfo, nullptr, &descriptorPool_), "chroma transfer descriptor pool");
    VkDescriptorSetAllocateInfo setInfo{};
    setInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    setInfo.descriptorPool = descriptorPool_;
    setInfo.descriptorSetCount = 1;
    setInfo.pSetLayouts = &descriptorLayout_;
    check(vkAllocateDescriptorSets(device_, &setInfo, &descriptorSet_), "chroma transfer descriptor set");

    VkCommandPoolCreateInfo commandPoolInfo{};
    commandPoolInfo.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    commandPoolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    commandPoolInfo.queueFamilyIndex = queueFamily_;
    check(vkCreateCommandPool(device_, &commandPoolInfo, nullptr, &commandPool_), "chroma transfer command pool");
    VkCommandBufferAllocateInfo commandInfo{};
    commandInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    commandInfo.commandPool = commandPool_;
    commandInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    commandInfo.commandBufferCount = 1;
    check(vkAllocateCommandBuffers(device_, &commandInfo, &command_), "chroma transfer command buffer");
    VkFenceCreateInfo fenceInfo{};
    fenceInfo.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    fenceInfo.flags = VK_FENCE_CREATE_SIGNALED_BIT;
    check(vkCreateFence(device_, &fenceInfo, nullptr, &fence_), "chroma transfer fence");
}

bool ChromaTransferGpu::ensureResources(const Params& params) {
    if (!params.donorWidth || !params.donorHeight || !params.fullWidth || !params.fullHeight) return false;
    // One donor cell is 2 donor pixels and 4 full pixels, so the two grids must line up exactly.
    if (params.fullWidth != params.donorWidth * 2u || params.fullHeight != params.donorHeight * 2u) {
        LOGE("CHROMA_TRANSFER_GEOMETRY donor=%ux%u full=%ux%u", params.donorWidth, params.donorHeight,
             params.fullWidth, params.fullHeight);
        return false;
    }
    const std::uint32_t cellW = params.donorWidth / 2u, cellH = params.donorHeight / 2u;
    const bool external = params.outView != VK_NULL_HANDLE;
    if (cellW == cellW_ && cellH == cellH_ && params.fullWidth == fullW_ && params.fullHeight == fullH_ &&
        external == externalOut_ && (external ? outView_ == params.outView : out_ != VK_NULL_HANDLE))
        return true;
    releaseOutput();
    destroyImage(donorCell_, donorCellMemory_, donorCellView_);
    destroyImage(fullCell_, fullCellMemory_, fullCellView_);
    cellW_ = cellW;
    cellH_ = cellH;
    fullW_ = params.fullWidth;
    fullH_ = params.fullHeight;
    externalOut_ = external;
    try {
        const VkImageUsageFlags kStorage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        createImage(VK_FORMAT_R32G32B32A32_SFLOAT, cellW_, cellH_, kStorage, donorCell_, donorCellMemory_,
                    donorCellView_);
        createImage(VK_FORMAT_R32_SFLOAT, cellW_, cellH_, kStorage, fullCell_, fullCellMemory_, fullCellView_);
        createImage(VK_FORMAT_R32G32B32A32_SFLOAT, cellW_, cellH_, kStorage, coeff_, coeffMemory_, coeffView_);
        // In-place: the caller's merge output is the destination, no second 50 MP image.
        if (external) outView_ = params.outView;
        else createImage(VK_FORMAT_R16G16B16A16_SFLOAT, fullW_, fullH_, kStorage, out_, outMemory_, outView_);
    } catch (...) {
        releaseOutput();
        destroyImage(donorCell_, donorCellMemory_, donorCellView_);
        destroyImage(fullCell_, fullCellMemory_, fullCellView_);
        return false;
    }
    layoutsReady_ = false;
    return true;
}

void ChromaTransferGpu::bindDescriptors(VkImageView donorView, VkImageView fullView) {
    const VkImageView supportView = supportView_ ? supportView_ : donorCellView_;
    const VkImageView views[7] = {donorView, fullView, donorCellView_, fullCellView_, coeffView_, outView_, supportView};
    VkDescriptorImageInfo infos[7]{};
    VkWriteDescriptorSet writes[7]{};
    for (std::uint32_t i = 0; i < 7; ++i) {
        infos[i].imageView = views[i];
        infos[i].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[i].dstSet = descriptorSet_;
        writes[i].dstBinding = i;
        writes[i].descriptorCount = 1;
        writes[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        writes[i].pImageInfo = &infos[i];
    }
    vkUpdateDescriptorSets(device_, 7, writes, 0, nullptr);
}

void ChromaTransferGpu::barrier(VkAccessFlags src, VkAccessFlags dst, VkPipelineStageFlags srcStage,
                                VkPipelineStageFlags dstStage, VkImage image, VkImageLayout oldLayout,
                                VkImageLayout newLayout) {
    if (!image) return;
    VkImageMemoryBarrier b{};
    b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    b.srcAccessMask = src;
    b.dstAccessMask = dst;
    b.oldLayout = oldLayout;
    b.newLayout = newLayout;
    b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = image;
    b.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    b.subresourceRange.levelCount = 1;
    b.subresourceRange.layerCount = 1;
    vkCmdPipelineBarrier(command_, srcStage, dstStage, 0, 0, nullptr, 0, nullptr, 1, &b);
}

void ChromaTransferGpu::record(VkImageView donorView, VkImageView fullView, const Params& params) {
    (void)donorView;
    (void)fullView;
    // Move the whole set into GENERAL once. The donor/full inputs are the merge outputs (already GENERAL); the owned
    // images start UNDEFINED.
    if (!layoutsReady_) {
        barrier(0, VK_ACCESS_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                donorCell_, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
        barrier(0, VK_ACCESS_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                fullCell_, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
        barrier(0, VK_ACCESS_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                coeff_, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
        if (out_)
            barrier(0, VK_ACCESS_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                    VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, out_, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
        layoutsReady_ = true;
    }
    // The merge wrote donor/full before this run; make those writes visible to the compute reads.
    {
        VkMemoryBarrier mb{};
        mb.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
        mb.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
        mb.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
        vkCmdPipelineBarrier(command_, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1,
                             &mb, 0, nullptr, 0, nullptr);
    }

    vkCmdBindDescriptorSets(command_, VK_PIPELINE_BIND_POINT_COMPUTE, pipelineLayout_, 0, 1, &descriptorSet_, 0,
                            nullptr);

    const std::uint32_t cellW = cellW_, cellH = cellH_;

    // Pass 1a: donor -> cell grid.
    vkCmdBindPipeline(command_, VK_PIPELINE_BIND_POINT_COMPUTE, cellDonorPipeline_);
    CellPush cp{cellW, cellH};
    vkCmdPushConstants(command_, pipelineLayout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(cp), &cp);
    vkCmdDispatch(command_, groups(cellW), groups(cellH), 1);
    barrier(VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL);

    // Pass 1b: full -> cell grid (luma).
    vkCmdBindPipeline(command_, VK_PIPELINE_BIND_POINT_COMPUTE, cellFullPipeline_);
    CellFullPush cfp{cellW, cellH, fullW_, fullH_};
    vkCmdPushConstants(command_, pipelineLayout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(cfp), &cfp);
    vkCmdDispatch(command_, groups(cellW), groups(cellH), 1);
    barrier(VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL);

    // Pass 2: guided filter coefficients.
    vkCmdBindPipeline(command_, VK_PIPELINE_BIND_POINT_COMPUTE, fitPipeline_);
    FitPush fp{cellW, cellH, params.eps};
    vkCmdPushConstants(command_, pipelineLayout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(fp), &fp);
    vkCmdDispatch(command_, groups(cellW), groups(cellH), 1);
    barrier(VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL);

    // Pass 3: apply at full resolution.
    vkCmdBindPipeline(command_, VK_PIPELINE_BIND_POINT_COMPUTE, applyPipeline_);
    ApplyPush ap{cellW, cellH, fullW_, fullH_, supportView_ ? 1u : 0u, params.exposureGain};
    vkCmdPushConstants(command_, pipelineLayout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(ap), &ap);
    vkCmdDispatch(command_, groups(fullW_), groups(fullH_), 1);
    // Make the result visible to the caller's projection pass.
    barrier(VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
            VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL);
}

bool ChromaTransferGpu::run(VkImage donorRgb, VkImageView donorView, VkImage fullRgb, VkImageView fullView,
                            const Params& params, Result* result) {
    (void)donorRgb;
    (void)fullRgb;
    if (result) *result = Result{};
    if (!device_ || !submit_) return false;
    supportView_ = params.supportView;
    if (!ensureResources(params)) return false;
    try {
        bindDescriptors(donorView, fullView);
        check(vkResetCommandBuffer(command_, 0), "chroma transfer reset command");
        VkCommandBufferBeginInfo begin{};
        begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        check(vkBeginCommandBuffer(command_, &begin), "chroma transfer begin");
        record(donorView, fullView, params);
        check(vkEndCommandBuffer(command_), "chroma transfer end");
        const auto t0 = std::chrono::steady_clock::now();
        VkSubmitInfo submitInfo{};
        submitInfo.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        submitInfo.commandBufferCount = 1;
        submitInfo.pCommandBuffers = &command_;
        check(vkResetFences(device_, 1, &fence_), "chroma transfer reset fence");
        submit_(submitInfo, fence_);
        check(vkWaitForFences(device_, 1, &fence_, VK_TRUE, UINT64_MAX), "chroma transfer wait");
        const double ms =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        if (result) {
            result->image = out_ ? out_ : fullRgb;
            result->view = outView_;
            result->format = VK_FORMAT_R16G16B16A16_SFLOAT;
            result->width = fullW_;
            result->height = fullH_;
            result->fitMs = 0.0;
            result->applyMs = ms;
        }
        return true;
    } catch (const std::exception& e) {
        LOGE("CHROMA_TRANSFER_FAIL %s", e.what());
        return false;
    }
}

void ChromaTransferGpu::releaseOutput() noexcept {
    if (!device_) return;
    if (out_ != VK_NULL_HANDLE) destroyImage(out_, outMemory_, outView_);
    else outView_ = VK_NULL_HANDLE;  // external: the merge output is the caller's to keep
    externalOut_ = false;
}

void ChromaTransferGpu::reset() noexcept {
    if (!device_) return;
    if (descriptorPool_) vkDestroyDescriptorPool(device_, descriptorPool_, nullptr);
    if (pipelineLayout_) vkDestroyPipelineLayout(device_, pipelineLayout_, nullptr);
    if (descriptorLayout_) vkDestroyDescriptorSetLayout(device_, descriptorLayout_, nullptr);
    for (VkPipeline* p : {&cellDonorPipeline_, &cellFullPipeline_, &fitPipeline_, &applyPipeline_})
        if (*p) vkDestroyPipeline(device_, *p, nullptr);
    if (commandPool_) vkDestroyCommandPool(device_, commandPool_, nullptr);
    if (fence_) vkDestroyFence(device_, fence_, nullptr);
    releaseOutput();
    destroyImage(donorCell_, donorCellMemory_, donorCellView_);
    destroyImage(fullCell_, fullCellMemory_, fullCellView_);
    destroyImage(coeff_, coeffMemory_, coeffView_);
    descriptorPool_ = VK_NULL_HANDLE;
    pipelineLayout_ = VK_NULL_HANDLE;
    descriptorLayout_ = VK_NULL_HANDLE;
    cellDonorPipeline_ = cellFullPipeline_ = fitPipeline_ = applyPipeline_ = VK_NULL_HANDLE;
    commandPool_ = VK_NULL_HANDLE;
    command_ = VK_NULL_HANDLE;
    fence_ = VK_NULL_HANDLE;
    cellW_ = cellH_ = fullW_ = fullH_ = 0;
    device_ = VK_NULL_HANDLE;
}

}  // namespace rawrcam::capture::multiframe::chroma_transfer
