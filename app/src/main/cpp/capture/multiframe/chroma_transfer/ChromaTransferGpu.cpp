#include "capture/multiframe/chroma_transfer/ChromaTransferGpu.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstring>
#include <stdexcept>
#include <string>
#include <vector>

#include "chroma_transfer_apply.h"
#include "chroma_transfer_cell_donor.h"
#include "chroma_transfer_cell_full.h"
#include "chroma_transfer_core.h"
#include "chroma_transfer_down.h"
#include "chroma_transfer_fit.h"
#include "chroma_transfer_level_probe.h"
#include "chroma_transfer_unwhiten.h"
#include "chroma_transfer_up_add.h"
#include "chroma_transfer_whiten.h"
#include "diagnostics/logging/NativeLog.h"

namespace rawrcam::capture::multiframe::chroma_transfer {
namespace {
constexpr std::uint32_t kLocal = 8;
constexpr std::uint32_t kPushBytes = 80;  // longest push block (apply); the range covers all passes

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
    float edgeLo;
    float edgeHi;
    float fullLumaA;
    float fullLumaB;
    float donorSlopeR;
    float donorSlopeG;
    float donorSlopeB;
    float donorOffsetR;
    float donorOffsetG;
    float donorOffsetB;
    float edgeSigLo;
    float edgeSigHi;
    std::uint32_t autoGain;
};
struct FitPush {
    std::uint32_t cellW;
    std::uint32_t cellH;
    float eps;
};
struct CoreNoisePush {
    float slopeR;
    float slopeG;
    float slopeB;
    float offsetR;
    float offsetG;
    float offsetB;
};
struct CoreDownPush {
    std::uint32_t dstW;
    std::uint32_t dstH;
};
struct CoreBandPush {
    std::uint32_t w;
    std::uint32_t h;
    float tLow;
    float tHigh;
};
struct CoreUpPush {
    std::uint32_t w;
    std::uint32_t h;
};

std::uint32_t groups(std::uint32_t extent) { return (extent + kLocal - 1) / kLocal; }

// Band noise variance for spatially correlated noise through the pyramid kernels (same 5-tap Gaussian down and 2x
// bilinear up as the core shaders). The donor noise is not white: it is a separable AR(1) field with lag-1
// correlation `rho` (see Params::donorNoiseCorr), so the band variances are simulated on that field, not on white
// noise. The result is the variance of each band relative to the unit-variance L0 field.
std::array<float, 4> computeChromaBandGains(float rho) {
    constexpr int N = 128;
    constexpr int kWarm = 64;
    const int M = N + kWarm;
    const double a = std::clamp(double(rho), 0.0, 0.9);
    const double s = 1.0 - a * a;
    std::vector<double> field(std::size_t(M) * M, 0.0);
    uint32_t state = 123456789u;
    const auto rnd = [&] {
        state = state * 1664525u + 1013904223u;
        return (double(state >> 8) / double(1u << 24) - 0.5) * 3.4641016;  // uniform -> unit variance
    };
    for (int y = 0; y < M; ++y)
        for (int x = 0; x < M; ++x) {
            double v = s * rnd();
            if (x > 0) v += a * field[std::size_t(y) * M + x - 1];
            if (y > 0) v += a * field[std::size_t(y - 1) * M + x];
            if (x > 0 && y > 0) v -= a * a * field[std::size_t(y - 1) * M + x - 1];
            field[std::size_t(y) * M + x] = v;
        }
    std::vector<float> l0(std::size_t(N) * N);
    double mean = 0.0, sq = 0.0;
    for (int y = 0; y < N; ++y)
        for (int x = 0; x < N; ++x) {
            const double v = field[std::size_t(kWarm + y) * M + kWarm + x];
            l0[std::size_t(y) * N + x] = float(v);
            mean += v;
            sq += v * v;
        }
    mean /= N * N;
    const double var = std::max(sq / (N * N) - mean * mean, 1e-12);
    const float norm = float(1.0 / std::sqrt(var));
    for (float& v : l0) v *= norm;
    static const float k[5] = {1.0f / 16.0f, 4.0f / 16.0f, 6.0f / 16.0f, 4.0f / 16.0f, 1.0f / 16.0f};
    auto down = [&](const std::vector<float>& in, int w, int h, std::vector<float>& out, int& ow, int& oh) {
        std::vector<float> tmp(std::size_t(w) * h);
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x) {
                float acc = 0.0f;
                for (int i = -2; i <= 2; ++i)
                    acc += k[i + 2] * in[std::size_t(y) * w + std::clamp(x + i, 0, w - 1)];
                tmp[std::size_t(y) * w + x] = acc;
            }
        ow = w / 2;
        oh = h / 2;
        out.assign(std::size_t(ow) * oh, 0.0f);
        for (int y = 0; y < oh; ++y)
            for (int x = 0; x < ow; ++x) {
                float acc = 0.0f;
                for (int j = -2; j <= 2; ++j)
                    acc += k[j + 2] * tmp[std::size_t(std::clamp(2 * y + j, 0, h - 1)) * w + 2 * x];
                out[std::size_t(y) * ow + x] = acc;
            }
    };
    auto up = [&](const std::vector<float>& in, int w, int h, int ow, int oh) {
        std::vector<float> out(std::size_t(ow) * oh, 0.0f);
        auto g = [&](int yy, int xx) {
            return in[std::size_t(std::clamp(yy, 0, h - 1)) * w + std::clamp(xx, 0, w - 1)];
        };
        for (int y = 0; y < oh; ++y) {
            const float fy = (y + 0.5f) * 0.5f - 0.5f;
            const int y0 = int(std::floor(fy));
            const float ty = fy - y0;
            for (int x = 0; x < ow; ++x) {
                const float fx = (x + 0.5f) * 0.5f - 0.5f;
                const int x0 = int(std::floor(fx));
                const float tx = fx - x0;
                out[std::size_t(y) * ow + x] =
                    (1 - ty) * ((1 - tx) * g(y0, x0) + tx * g(y0, x0 + 1)) +
                    ty * ((1 - tx) * g(y0 + 1, x0) + tx * g(y0 + 1, x0 + 1));
            }
        }
        return out;
    };
    std::vector<float> l1, l2, l3, l4;
    int w0 = N, h0 = N, w1 = 0, h1 = 0, w2 = 0, h2 = 0, w3 = 0, h3 = 0, w4 = 0, h4 = 0;
    down(l0, w0, h0, l1, w1, h1);
    down(l1, w1, h1, l2, w2, h2);
    down(l2, w2, h2, l3, w3, h3);
    down(l3, w3, h3, l4, w4, h4);
    std::array<float, 4> out{};
    const std::vector<float>* lvls[4] = {&l0, &l1, &l2, &l3};
    const std::vector<float>* nxts[4] = {&l1, &l2, &l3, &l4};
    const int lws[4] = {w0, w1, w2, w3}, lhs[4] = {h0, h1, h2, h3};
    const int nws[4] = {w1, w2, w3, w4}, nhs[4] = {h1, h2, h3, h4};
    for (int b = 0; b < 4; ++b) {
        const auto u = up(*nxts[b], nws[b], nhs[b], lws[b], lhs[b]);
        double v = 0.0;
        for (std::size_t i = 0; i < lvls[b]->size(); ++i) {
            const double d = double((*lvls[b])[i]) - double(u[i]);
            v += d * d;
        }
        out[b] = float(v / double(lvls[b]->size()));
    }
    return out;
}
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

    VkDescriptorSetLayoutBinding bindings[8]{};
    for (std::uint32_t i = 0; i < 8; ++i) {
        bindings[i].binding = i;
        bindings[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        bindings[i].descriptorCount = 1;
        bindings[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    }
    VkDescriptorSetLayoutCreateInfo layoutInfo{};
    layoutInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    layoutInfo.bindingCount = 8;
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
    makePipeline(chroma_transfer_level_probe_spv, chroma_transfer_level_probe_spv_size, &levelProbePipeline_);
    makePipeline(chroma_transfer_fit_spv, chroma_transfer_fit_spv_size, &fitPipeline_);
    makePipeline(chroma_transfer_apply_spv, chroma_transfer_apply_spv_size, &applyPipeline_);

    // Donor chroma coring uses its own 3-binding layout: up to two inputs + one output per pass.
    VkDescriptorSetLayoutBinding coreBindings[3]{};
    for (std::uint32_t i = 0; i < 3; ++i) {
        coreBindings[i].binding = i;
        coreBindings[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        coreBindings[i].descriptorCount = 1;
        coreBindings[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    }
    VkDescriptorSetLayoutCreateInfo coreLayoutInfo{};
    coreLayoutInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    coreLayoutInfo.bindingCount = 3;
    coreLayoutInfo.pBindings = coreBindings;
    check(vkCreateDescriptorSetLayout(device_, &coreLayoutInfo, nullptr, &coreLayout_),
          "chroma transfer core layout");
    VkPipelineLayoutCreateInfo corePipelineInfo{};
    corePipelineInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    corePipelineInfo.setLayoutCount = 1;
    corePipelineInfo.pSetLayouts = &coreLayout_;
    corePipelineInfo.pushConstantRangeCount = 1;
    corePipelineInfo.pPushConstantRanges = &pushRange;
    check(vkCreatePipelineLayout(device_, &corePipelineInfo, nullptr, &corePipelineLayout_),
          "chroma transfer core pipeline layout");
    const auto makeCorePipeline = [&](const unsigned char* spv, std::size_t bytes, VkPipeline* out) {
        VkShaderModuleCreateInfo moduleInfo{};
        moduleInfo.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
        moduleInfo.codeSize = bytes;
        moduleInfo.pCode = reinterpret_cast<const std::uint32_t*>(spv);
        VkShaderModule module = VK_NULL_HANDLE;
        check(vkCreateShaderModule(device_, &moduleInfo, nullptr, &module), "chroma transfer core shader module");
        VkPipelineShaderStageCreateInfo stage{};
        stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        stage.module = module;
        stage.pName = "main";
        VkComputePipelineCreateInfo info{};
        info.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
        info.stage = stage;
        info.layout = corePipelineLayout_;
        const VkResult result = vkCreateComputePipelines(device_, VK_NULL_HANDLE, 1, &info, nullptr, out);
        vkDestroyShaderModule(device_, module, nullptr);
        check(result, "chroma transfer core compute pipeline");
    };
    makeCorePipeline(chroma_transfer_whiten_spv, chroma_transfer_whiten_spv_size, &whitenPipeline_);
    makeCorePipeline(chroma_transfer_down_spv, chroma_transfer_down_spv_size, &downPipeline_);
    makeCorePipeline(chroma_transfer_core_spv, chroma_transfer_core_spv_size, &coreBandPipeline_);
    makeCorePipeline(chroma_transfer_up_add_spv, chroma_transfer_up_add_spv_size, &coreUpAddPipeline_);
    makeCorePipeline(chroma_transfer_unwhiten_spv, chroma_transfer_unwhiten_spv_size, &unwhitenPipeline_);

    VkDescriptorPoolSize corePoolSizes[] = {{VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 3 * 16}};
    VkDescriptorPoolCreateInfo corePoolInfo{};
    corePoolInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    corePoolInfo.maxSets = 16;
    corePoolInfo.poolSizeCount = 1;
    corePoolInfo.pPoolSizes = corePoolSizes;
    check(vkCreateDescriptorPool(device_, &corePoolInfo, nullptr, &corePool_), "chroma transfer core descriptor pool");

    VkDescriptorPoolSize poolSizes[] = {{VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 8}};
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
    createImage(VK_FORMAT_R32G32B32A32_SFLOAT, 1u, 1u,
                VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, probeImage_, probeMemory_, probeView_);
    VkBufferCreateInfo bufferInfo{};
    bufferInfo.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bufferInfo.size = 16;
    bufferInfo.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    bufferInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    check(vkCreateBuffer(device_, &bufferInfo, nullptr, &probeReadback_), "chroma transfer probe buffer");
    VkMemoryRequirements bufferReq{};
    vkGetBufferMemoryRequirements(device_, probeReadback_, &bufferReq);
    VkMemoryAllocateInfo bufferAlloc{};
    bufferAlloc.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    bufferAlloc.allocationSize = bufferReq.size;
    bufferAlloc.memoryTypeIndex =
        memoryType(bufferReq.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    check(vkAllocateMemory(device_, &bufferAlloc, nullptr, &probeReadbackMemory_), "chroma transfer probe memory");
    check(vkBindBufferMemory(device_, probeReadback_, probeReadbackMemory_, 0), "chroma transfer probe bind");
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
    for (int i = 0; i < 5; ++i) {
        destroyImage(zImage_[i], zMemory_[i], zView_[i]);
        zW_[i] = zH_[i] = 0;
    }
    coreLayoutsReady_ = false;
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
        zW_[0] = cellW_;
        zH_[0] = cellH_;
        for (int i = 1; i < 5; ++i) {
            zW_[i] = std::max(1u, zW_[i - 1] / 2u);
            zH_[i] = std::max(1u, zH_[i - 1] / 2u);
        }
        for (int i = 0; i < 5; ++i)
            createImage(VK_FORMAT_R32G32_SFLOAT, zW_[i], zH_[i], kStorage, zImage_[i], zMemory_[i], zView_[i]);
        // In-place: the caller's merge output is the destination, no second 50 MP image.
        if (external) outView_ = params.outView;
        else createImage(VK_FORMAT_R16G16B16A16_SFLOAT, fullW_, fullH_, kStorage, out_, outMemory_, outView_);
    } catch (...) {
        releaseOutput();
        destroyImage(donorCell_, donorCellMemory_, donorCellView_);
        destroyImage(fullCell_, fullCellMemory_, fullCellView_);
        for (int i = 0; i < 5; ++i) destroyImage(zImage_[i], zMemory_[i], zView_[i]);
        return false;
    }
    layoutsReady_ = false;
    return true;
}

void ChromaTransferGpu::bindDescriptors(VkImageView donorView, VkImageView fullView) {
    const VkImageView supportView = supportView_ ? supportView_ : donorCellView_;
    const VkImageView views[8] = {donorView, fullView, donorCellView_, fullCellView_,
                                  coeffView_, outView_, supportView, probeView_};
    VkDescriptorImageInfo infos[8]{};
    VkWriteDescriptorSet writes[8]{};
    for (std::uint32_t i = 0; i < 8; ++i) {
        infos[i].imageView = views[i];
        infos[i].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[i].dstSet = descriptorSet_;
        writes[i].dstBinding = i;
        writes[i].descriptorCount = 1;
        writes[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        writes[i].pImageInfo = &infos[i];
    }
    vkUpdateDescriptorSets(device_, 8, writes, 0, nullptr);
}

void ChromaTransferGpu::barrier(VkAccessFlags src, VkAccessFlags dst, VkPipelineStageFlags srcStage,
                                VkPipelineStageFlags dstStage, VkImage image, VkImageLayout oldLayout,
                                VkImageLayout newLayout) {
    if (!image) {
        VkMemoryBarrier mb{};
        mb.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
        mb.srcAccessMask = src;
        mb.dstAccessMask = dst;
        vkCmdPipelineBarrier(command_, srcStage, dstStage, 0, 1, &mb, 0, nullptr, 0, nullptr);
        return;
    }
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

    // Pass 1c: measure the real full/donor level ratio on the aligned cell grid and copy it back for the host.
    barrier(0, VK_ACCESS_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, probeImage_, VK_IMAGE_LAYOUT_UNDEFINED,
            VK_IMAGE_LAYOUT_GENERAL);
    vkCmdBindPipeline(command_, VK_PIPELINE_BIND_POINT_COMPUTE, levelProbePipeline_);
    {
        CellPush lp{cellW, cellH};
        vkCmdPushConstants(command_, pipelineLayout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(lp), &lp);
        vkCmdDispatch(command_, 1, 1, 1);
    }
    barrier(VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
            VK_PIPELINE_STAGE_TRANSFER_BIT, probeImage_, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL);
    {
        VkBufferImageCopy region{};
        region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        region.imageExtent = {1, 1, 1};
        vkCmdCopyImageToBuffer(command_, probeImage_, VK_IMAGE_LAYOUT_GENERAL, probeReadback_, 1, &region);
    }
    barrier(VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, probeImage_, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL);

    // Pass 2: guided filter coefficients.
    vkCmdBindPipeline(command_, VK_PIPELINE_BIND_POINT_COMPUTE, fitPipeline_);
    FitPush fp{cellW, cellH, params.eps};
    vkCmdPushConstants(command_, pipelineLayout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(fp), &fp);
    vkCmdDispatch(command_, groups(cellW), groups(cellH), 1);
    barrier(VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL);

    // Donor chroma coring: adaptive multi-band coring on the cell grid, between the cell passes and the apply.
    if (params.chromaCore && zView_[0] != VK_NULL_HANDLE) {
        if (!coreLayoutsReady_) {
            for (int i = 0; i < 5; ++i)
                barrier(0, VK_ACCESS_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, zImage_[i], VK_IMAGE_LAYOUT_UNDEFINED,
                        VK_IMAGE_LAYOUT_GENERAL);
            coreLayoutsReady_ = true;
        }
        check(vkResetDescriptorPool(device_, corePool_, 0), "chroma transfer core reset pool");
        const auto makeCoreSet = [&](VkImageView a, VkImageView b, VkImageView c) {
            VkDescriptorSet set = VK_NULL_HANDLE;
            VkDescriptorSetAllocateInfo sai{};
            sai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
            sai.descriptorPool = corePool_;
            sai.descriptorSetCount = 1;
            sai.pSetLayouts = &coreLayout_;
            check(vkAllocateDescriptorSets(device_, &sai, &set), "chroma transfer core set");
            const VkImageView views[3] = {a, b, c};
            VkDescriptorImageInfo infos[3]{};
            VkWriteDescriptorSet writes[3]{};
            for (int i = 0; i < 3; ++i) {
                infos[i].imageView = views[i];
                infos[i].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
                writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
                writes[i].dstSet = set;
                writes[i].dstBinding = std::uint32_t(i);
                writes[i].descriptorCount = 1;
                writes[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
                writes[i].pImageInfo = &infos[i];
            }
            vkUpdateDescriptorSets(device_, 3, writes, 0, nullptr);
            return set;
        };
        const auto dispatchCore = [&](VkPipeline pipe, VkDescriptorSet set, const void* push, std::uint32_t bytes,
                                      std::uint32_t w, std::uint32_t h) {
            vkCmdBindPipeline(command_, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
            vkCmdBindDescriptorSets(command_, VK_PIPELINE_BIND_POINT_COMPUTE, corePipelineLayout_, 0, 1, &set, 0,
                                    nullptr);
            vkCmdPushConstants(command_, corePipelineLayout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, bytes, push);
            vkCmdDispatch(command_, groups(w), groups(h), 1);
            barrier(VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT,
                    VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_NULL_HANDLE,
                    VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL);
        };
        // Pass 0: whiten the donor cell chroma (unit, decorrelated noise on both axes).
        CoreNoisePush np{params.donorNoiseSlope[0], params.donorNoiseSlope[1], params.donorNoiseSlope[2],
                         params.donorNoiseOffset[0], params.donorNoiseOffset[1], params.donorNoiseOffset[2]};
        dispatchCore(whitenPipeline_, makeCoreSet(donorCellView_, zView_[0], zView_[0]), &np, sizeof(np), cellW,
                     cellH);
        // Pass 1: 4-level pyramid of the whitened axes.
        for (int i = 0; i < 4; ++i) {
            CoreDownPush dp{zW_[i + 1], zH_[i + 1]};
            dispatchCore(downPipeline_, makeCoreSet(zView_[i], zView_[i + 1], zView_[i + 1]), &dp, sizeof(dp),
                         zW_[i + 1], zH_[i + 1]);
        }
        // Pass 2: per-band coring with the sigma calculated from the correlated-noise pyramid kernels. The fourth
        // band (L3 - up(L4)) covers the coarse scale where the low-frequency donor chroma noise lives.
        const auto bandGain = computeChromaBandGains(params.donorNoiseCorr);
        const float tLow = std::max(0.05f, params.coreLow);
        const float tHigh = std::max(tLow + 0.05f, params.coreHigh);
        for (int i = 0; i < 4; ++i) {
            const float sigma = std::sqrt(std::max(bandGain[i], 1e-12f));
            CoreBandPush bp{zW_[i], zH_[i], tLow * sigma, tHigh * sigma};
            dispatchCore(coreBandPipeline_, makeCoreSet(zView_[i], zView_[i + 1], zView_[i]), &bp, sizeof(bp),
                         zW_[i], zH_[i]);
        }
        // Pass 3: reconstruct the filtered axes, coarse to fine (band buffers overwritten in place).
        for (int i = 3; i >= 0; --i) {
            CoreUpPush up{zW_[i], zH_[i]};
            dispatchCore(coreUpAddPipeline_, makeCoreSet(zView_[i + 1], zView_[i], zView_[i]), &up, sizeof(up),
                         zW_[i], zH_[i]);
        }
        // Pass 4: unwhiten back onto the donor cell grid in place; the cell luma is unchanged.
        dispatchCore(unwhitenPipeline_, makeCoreSet(donorCellView_, zView_[0], donorCellView_), &np, sizeof(np),
                     cellW, cellH);
    }

    // Pass 3: apply at full resolution. The coring passes rebound set 0 with the core layout, so the apply's
    // descriptor set has to be bound again.
    vkCmdBindPipeline(command_, VK_PIPELINE_BIND_POINT_COMPUTE, applyPipeline_);
    vkCmdBindDescriptorSets(command_, VK_PIPELINE_BIND_POINT_COMPUTE, pipelineLayout_, 0, 1, &descriptorSet_, 0,
                            nullptr);
    ApplyPush ap{cellW,
                 cellH,
                 fullW_,
                 fullH_,
                 supportView_ ? 1u : 0u,
                 params.exposureGain,
                 params.edgeLo,
                 params.edgeHi,
                 params.fullLumaNoiseA,
                 params.fullLumaNoiseB,
                 params.donorNoiseSlope[0],
                 params.donorNoiseSlope[1],
                 params.donorNoiseSlope[2],
                 params.donorNoiseOffset[0],
                 params.donorNoiseOffset[1],
                 params.donorNoiseOffset[2],
                 params.edgeSigLo,
                 params.edgeSigHi,
                 params.autoExposureGain ? 1u : 0u};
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
            result->exposureGain = params.exposureGain;
            if (params.autoExposureGain && probeReadbackMemory_) {
                void* mapped = nullptr;
                if (vkMapMemory(device_, probeReadbackMemory_, 0, sizeof(float), 0, &mapped) == VK_SUCCESS && mapped) {
                    float measured = 1.0f;
                    std::memcpy(&measured, mapped, sizeof(float));
                    vkUnmapMemory(device_, probeReadbackMemory_);
                    if (std::isfinite(measured) && measured > 0.0f)
                        result->exposureGain = std::clamp(measured, 0.05f, 20.0f);
                }
            }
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
    if (corePool_) vkDestroyDescriptorPool(device_, corePool_, nullptr);
    if (corePipelineLayout_) vkDestroyPipelineLayout(device_, corePipelineLayout_, nullptr);
    if (coreLayout_) vkDestroyDescriptorSetLayout(device_, coreLayout_, nullptr);
    for (VkPipeline* p : {&whitenPipeline_, &downPipeline_, &coreBandPipeline_, &coreUpAddPipeline_,
                          &unwhitenPipeline_})
        if (*p) vkDestroyPipeline(device_, *p, nullptr);
    for (int i = 0; i < 5; ++i) destroyImage(zImage_[i], zMemory_[i], zView_[i]);
    if (descriptorPool_) vkDestroyDescriptorPool(device_, descriptorPool_, nullptr);
    if (pipelineLayout_) vkDestroyPipelineLayout(device_, pipelineLayout_, nullptr);
    if (descriptorLayout_) vkDestroyDescriptorSetLayout(device_, descriptorLayout_, nullptr);
    for (VkPipeline* p : {&cellDonorPipeline_, &cellFullPipeline_, &levelProbePipeline_, &fitPipeline_,
                          &applyPipeline_})
        if (*p) vkDestroyPipeline(device_, *p, nullptr);
    if (commandPool_) vkDestroyCommandPool(device_, commandPool_, nullptr);
    if (fence_) vkDestroyFence(device_, fence_, nullptr);
    releaseOutput();
    destroyImage(donorCell_, donorCellMemory_, donorCellView_);
    destroyImage(fullCell_, fullCellMemory_, fullCellView_);
    destroyImage(coeff_, coeffMemory_, coeffView_);
    destroyImage(probeImage_, probeMemory_, probeView_);
    if (probeReadback_) vkDestroyBuffer(device_, probeReadback_, nullptr);
    if (probeReadbackMemory_) vkFreeMemory(device_, probeReadbackMemory_, nullptr);
    probeReadback_ = VK_NULL_HANDLE;
    probeReadbackMemory_ = VK_NULL_HANDLE;
    descriptorPool_ = VK_NULL_HANDLE;
    pipelineLayout_ = VK_NULL_HANDLE;
    descriptorLayout_ = VK_NULL_HANDLE;
    corePool_ = VK_NULL_HANDLE;
    corePipelineLayout_ = VK_NULL_HANDLE;
    coreLayout_ = VK_NULL_HANDLE;
    cellDonorPipeline_ = cellFullPipeline_ = levelProbePipeline_ = fitPipeline_ = applyPipeline_ = VK_NULL_HANDLE;
    whitenPipeline_ = downPipeline_ = coreBandPipeline_ = coreUpAddPipeline_ = unwhitenPipeline_ = VK_NULL_HANDLE;
    for (int i = 0; i < 5; ++i) zW_[i] = zH_[i] = 0;
    coreLayoutsReady_ = false;
    commandPool_ = VK_NULL_HANDLE;
    command_ = VK_NULL_HANDLE;
    fence_ = VK_NULL_HANDLE;
    cellW_ = cellH_ = fullW_ = fullH_ = 0;
    device_ = VK_NULL_HANDLE;
}

}  // namespace rawrcam::capture::multiframe::chroma_transfer
