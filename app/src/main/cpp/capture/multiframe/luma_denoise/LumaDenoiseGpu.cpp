#include "capture/multiframe/luma_denoise/LumaDenoiseGpu.h"

#include <algorithm>
#include <cmath>
#include <deque>
#include <stdexcept>
#include <string>
#include <vector>

#include "diagnostics/logging/NativeLog.h"
#include "luma_denoise_alpha.h"
#include "luma_denoise_band.h"
#include "luma_denoise_commit.h"
#include "luma_denoise_down.h"
#include "luma_denoise_energy.h"
#include "luma_denoise_up_add.h"
#include "luma_denoise_vst.h"

namespace rawrcam::capture::multiframe {
namespace {
constexpr std::uint32_t kLocal = 8;
constexpr std::uint32_t kPushBytes = 64;

void check(VkResult result, const char* operation) {
    if (result != VK_SUCCESS) throw std::runtime_error(std::string(operation) + " VkResult=" + std::to_string(result));
}

struct VstPush {
    float a;
    float b;
    float gain;
};
struct CommitPush {
    float a;
    float b;
};
struct SizePush {
    std::uint32_t w;
    std::uint32_t h;
};
struct DownPush {
    std::uint32_t w;
    std::uint32_t h;
};
struct AlphaPush {
    std::uint32_t w;
    std::uint32_t h;
    std::uint32_t dcgW;
    std::uint32_t dcgH;
    std::uint32_t upsample;
    float varN;
    float varND;
    float tLow;
    float tHigh;
};

std::uint32_t groups(std::uint32_t extent) { return (extent + kLocal - 1) / kLocal; }

// Band noise gain for unit white noise through the GPU pyramid (5-tap Gaussian down at even samples, 2x bilinear up).
// Calculated once from the same kernels the shaders use, so no per-band constant is hardcoded.
std::array<float, 3> computeBandGains() {
    constexpr int N = 128;
    static const float k[5] = {1.0f / 16.0f, 4.0f / 16.0f, 6.0f / 16.0f, 4.0f / 16.0f, 1.0f / 16.0f};
    auto down = [&](const std::vector<float>& in, int w, int h, std::vector<float>& out, int& ow, int& oh) {
        std::vector<float> tmp(std::size_t(w) * h);
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x) {
                float a = 0.0f;
                for (int i = -2; i <= 2; ++i) a += k[i + 2] * in[std::size_t(y) * w + std::clamp(x + i, 0, w - 1)];
                tmp[std::size_t(y) * w + x] = a;
            }
        ow = w / 2;
        oh = h / 2;
        out.assign(std::size_t(ow) * oh, 0.0f);
        for (int y = 0; y < oh; ++y)
            for (int x = 0; x < ow; ++x) {
                float a = 0.0f;
                for (int j = -2; j <= 2; ++j)
                    a += k[j + 2] * tmp[std::size_t(std::clamp(2 * y + j, 0, h - 1)) * w + 2 * x];
                out[std::size_t(y) * ow + x] = a;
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
    std::vector<float> l0(std::size_t(N) * N);
    uint32_t s = 123456789u;
    for (float& v : l0) {
        s = s * 1664525u + 1013904223u;
        v = (float(s >> 8) / float(1u << 24) - 0.5f) * 3.4641016f;  // uniform -> unit variance
    }
    std::vector<float> l1, l2, l3;
    int w0 = N, h0 = N, w1 = 0, h1 = 0, w2 = 0, h2 = 0, w3 = 0, h3 = 0;
    down(l0, w0, h0, l1, w1, h1);
    down(l1, w1, h1, l2, w2, h2);
    down(l2, w2, h2, l3, w3, h3);
    std::array<float, 3> out{};
    const std::vector<float>* lvls[3] = {&l0, &l1, &l2};
    const std::vector<float>* nxts[3] = {&l1, &l2, &l3};
    const int lws[3] = {w0, w1, w2}, lhs[3] = {h0, h1, h2};
    const int nws[3] = {w1, w2, w3}, nhs[3] = {h1, h2, h3};
    for (int b = 0; b < 3; ++b) {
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

// Noise variance after the VST on a flat field at `level` with the fitted model (the transform is designed to make
// this ~1; the calculation catches a mismatched/noisy model scale).
float flatVstVar(float a, float b, float level) {
    if (!(a > 1e-9f)) return 1.0f;  // scale mode: y / sqrt(b) normalises the variance to 1 as well
    constexpr int N = 4096;
    uint32_t s = 987654321u;
    auto rnd = [&] {
        s = s * 1664525u + 1013904223u;
        return float(s >> 8) / float(1u << 24);
    };
    const float sigma = std::sqrt(std::max(a * level + b, 1e-20f));
    double sum = 0.0, sq = 0.0;
    for (int i = 0; i < N; i += 2) {
        const float u1 = std::max(rnd(), 1e-6f), u2 = rnd();
        const float r = std::sqrt(-2.0f * std::log(u1));
        const float z0 = r * std::cos(6.2831853f * u2);
        const float z1 = r * std::sin(6.2831853f * u2);
        for (float z : {z0, z1}) {
            const float y = level + sigma * z;
            const float t = (2.0f / a) * std::sqrt(std::max(a * y + 0.375f * a * a + b, 0.0f));
            sum += t;
            sq += double(t) * t;
        }
    }
    const double var = sq / N - (sum / N) * (sum / N);
    return float(std::clamp(var, 0.25, 4.0));
}
}  // namespace

LumaDenoiseGpu::~LumaDenoiseGpu() { reset(); }

std::uint32_t LumaDenoiseGpu::memoryType(std::uint32_t bits, VkMemoryPropertyFlags flags) const {
    VkPhysicalDeviceMemoryProperties props{};
    vkGetPhysicalDeviceMemoryProperties(physical_, &props);
    for (std::uint32_t i = 0; i < props.memoryTypeCount; ++i)
        if ((bits & (1u << i)) && (props.memoryTypes[i].propertyFlags & flags) == flags) return i;
    throw std::runtime_error("luma denoise: no matching memory type");
}

void LumaDenoiseGpu::createImage(Img& img, std::uint32_t w, std::uint32_t h) {
    img = {};
    img.w = w;
    img.h = h;
    VkImageCreateInfo ci{};
    ci.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    ci.imageType = VK_IMAGE_TYPE_2D;
    ci.format = VK_FORMAT_R32_SFLOAT;
    ci.extent = {w, h, 1};
    ci.mipLevels = 1;
    ci.arrayLayers = 1;
    ci.samples = VK_SAMPLE_COUNT_1_BIT;
    ci.tiling = VK_IMAGE_TILING_OPTIMAL;
    ci.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    check(vkCreateImage(device_, &ci, nullptr, &img.image), "luma denoise image");
    VkMemoryRequirements req{};
    vkGetImageMemoryRequirements(device_, img.image, &req);
    VkMemoryAllocateInfo ai{};
    ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = memoryType(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    check(vkAllocateMemory(device_, &ai, nullptr, &img.memory), "luma denoise memory");
    check(vkBindImageMemory(device_, img.image, img.memory, 0), "luma denoise bind");
    VkImageViewCreateInfo vi{};
    vi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    vi.image = img.image;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = VK_FORMAT_R32_SFLOAT;
    vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    check(vkCreateImageView(device_, &vi, nullptr, &img.view), "luma denoise view");
}

void LumaDenoiseGpu::destroyImage(Img& img) noexcept {
    if (img.view) vkDestroyImageView(device_, img.view, nullptr);
    if (img.image) vkDestroyImage(device_, img.image, nullptr);
    if (img.memory) vkFreeMemory(device_, img.memory, nullptr);
    img = {};
}

void LumaDenoiseGpu::initialize(VkPhysicalDevice physical, VkDevice device, std::uint32_t queueFamily, Submit submit) {
    reset();
    if (!physical || !device || !submit) throw std::invalid_argument("luma denoise: invalid initialize");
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
    VkDescriptorSetLayoutCreateInfo dl{};
    dl.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    dl.bindingCount = 3;
    dl.pBindings = bindings;
    check(vkCreateDescriptorSetLayout(device_, &dl, nullptr, &descriptorLayout_), "luma denoise layout");

    VkPushConstantRange pcr{};
    pcr.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    pcr.size = kPushBytes;
    VkPipelineLayoutCreateInfo pl{};
    pl.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    pl.setLayoutCount = 1;
    pl.pSetLayouts = &descriptorLayout_;
    pl.pushConstantRangeCount = 1;
    pl.pPushConstantRanges = &pcr;
    check(vkCreatePipelineLayout(device_, &pl, nullptr, &pipelineLayout_), "luma denoise pipeline layout");

    const auto makePipeline = [&](const unsigned char* spv, std::size_t bytes, VkPipeline* out) {
        VkShaderModuleCreateInfo mi{};
        mi.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
        mi.codeSize = bytes;
        mi.pCode = reinterpret_cast<const std::uint32_t*>(spv);
        VkShaderModule module = VK_NULL_HANDLE;
        check(vkCreateShaderModule(device_, &mi, nullptr, &module), "luma denoise shader module");
        VkPipelineShaderStageCreateInfo stage{};
        stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        stage.module = module;
        stage.pName = "main";
        VkComputePipelineCreateInfo info{};
        info.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
        info.stage = stage;
        info.layout = pipelineLayout_;
        const VkResult r = vkCreateComputePipelines(device_, VK_NULL_HANDLE, 1, &info, nullptr, out);
        vkDestroyShaderModule(device_, module, nullptr);
        check(r, "luma denoise pipeline");
    };
    makePipeline(luma_denoise_vst_spv, luma_denoise_vst_spv_size, &vstPipeline_);
    makePipeline(luma_denoise_down_spv, luma_denoise_down_spv_size, &downPipeline_);
    makePipeline(luma_denoise_band_spv, luma_denoise_band_spv_size, &bandPipeline_);
    makePipeline(luma_denoise_energy_spv, luma_denoise_energy_spv_size, &energyPipeline_);
    makePipeline(luma_denoise_alpha_spv, luma_denoise_alpha_spv_size, &alphaPipeline_);
    makePipeline(luma_denoise_up_add_spv, luma_denoise_up_add_spv_size, &upAddPipeline_);
    makePipeline(luma_denoise_commit_spv, luma_denoise_commit_spv_size, &commitPipeline_);

    VkDescriptorPoolSize poolSizes[] = {{VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 3 * 32}};
    VkDescriptorPoolCreateInfo pi{};
    pi.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    pi.maxSets = 32;
    pi.poolSizeCount = 1;
    pi.pPoolSizes = poolSizes;
    check(vkCreateDescriptorPool(device_, &pi, nullptr, &descriptorPool_), "luma denoise descriptor pool");

    VkCommandPoolCreateInfo cpi{};
    cpi.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    cpi.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    cpi.queueFamilyIndex = queueFamily_;
    check(vkCreateCommandPool(device_, &cpi, nullptr, &commandPool_), "luma denoise command pool");
    VkCommandBufferAllocateInfo cbi{};
    cbi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    cbi.commandPool = commandPool_;
    cbi.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbi.commandBufferCount = 1;
    check(vkAllocateCommandBuffers(device_, &cbi, &command_), "luma denoise command buffer");
    VkFenceCreateInfo fci{};
    fci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    fci.flags = VK_FENCE_CREATE_SIGNALED_BIT;
    check(vkCreateFence(device_, &fci, nullptr, &fence_), "luma denoise fence");
}

namespace {
void recordBarrier(VkCommandBuffer cmd, VkAccessFlags src, VkAccessFlags dst, VkPipelineStageFlags srcStage,
                   VkPipelineStageFlags dstStage) {
    VkMemoryBarrier mb{};
    mb.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
    mb.srcAccessMask = src;
    mb.dstAccessMask = dst;
    vkCmdPipelineBarrier(cmd, srcStage, dstStage, 0, 1, &mb, 0, nullptr, 0, nullptr);
}

void recordTransition(VkCommandBuffer cmd, const std::vector<VkImageView>&, const std::vector<VkImage>& images) {
    std::vector<VkImageMemoryBarrier> barriers;
    barriers.reserve(images.size());
    for (VkImage image : images) {
        VkImageMemoryBarrier b{};
        b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        b.srcAccessMask = 0;
        b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
        b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = image;
        b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        barriers.push_back(b);
    }
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr,
                         0, nullptr, std::uint32_t(barriers.size()), barriers.data());
}
}  // namespace

bool LumaDenoiseGpu::run(VkImage rgbImage, VkImageView rgbView, VkImage donorImage, VkImageView donorView,
                         const Params& params) {
    (void)rgbImage;
    (void)donorImage;
    if (!device_ || !submit_ || !rgbView || !donorView) return false;
    const std::uint32_t W = params.width, H = params.height, DW = params.donorWidth, DH = params.donorHeight;
    if (!W || !H || !DW || !DH || W != DW * 2u || H != DH * 2u) return false;
    if ((W % 8u) || (H % 8u) || (DW % 4u) || (DH % 4u)) return false;

    std::deque<Img> pool;
    const auto create = [&](std::uint32_t w, std::uint32_t h) -> Img& {
        pool.emplace_back();
        createImage(pool.back(), w, h);
        return pool.back();
    };
    const auto cleanup = [&] {
        for (auto& img : pool) destroyImage(img);
        pool.clear();
    };
    const auto dispatch = [&](VkPipeline pipeline, VkImageView a, VkImageView b, VkImageView c, const void* push,
                              std::uint32_t pushBytes, std::uint32_t w, std::uint32_t h) {
        // One descriptor set per pass: the passes share one command buffer, and a single set would be read with the
        // last update's views when the command buffer finally executes.
        VkDescriptorSet set = VK_NULL_HANDLE;
        VkDescriptorSetAllocateInfo sai{};
        sai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        sai.descriptorPool = descriptorPool_;
        sai.descriptorSetCount = 1;
        sai.pSetLayouts = &descriptorLayout_;
        check(vkAllocateDescriptorSets(device_, &sai, &set), "luma denoise descriptor set");
        const VkImageView views[3] = {a, b, c};
        VkDescriptorImageInfo infos[3]{};
        VkWriteDescriptorSet writes[3]{};
        for (std::uint32_t i = 0; i < 3; ++i) {
            infos[i].imageView = views[i];
            infos[i].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
            writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            writes[i].dstSet = set;
            writes[i].dstBinding = i;
            writes[i].descriptorCount = 1;
            writes[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
            writes[i].pImageInfo = &infos[i];
        }
        vkUpdateDescriptorSets(device_, 3, writes, 0, nullptr);
        vkCmdBindPipeline(command_, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
        vkCmdBindDescriptorSets(command_, VK_PIPELINE_BIND_POINT_COMPUTE, pipelineLayout_, 0, 1, &set, 0, nullptr);
        vkCmdPushConstants(command_, pipelineLayout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, pushBytes, push);
        vkCmdDispatch(command_, groups(w), groups(h), 1);
        recordBarrier(command_, VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
                      VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
    };
    const auto beginCommand = [&] {
        check(vkResetCommandBuffer(command_, 0), "luma denoise reset command");
        VkCommandBufferBeginInfo bi{};
        bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        check(vkBeginCommandBuffer(command_, &bi), "luma denoise begin");
    };
    const auto submitAndWait = [&] {
        check(vkEndCommandBuffer(command_), "luma denoise end");
        VkSubmitInfo si{};
        si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        si.commandBufferCount = 1;
        si.pCommandBuffers = &command_;
        check(vkResetFences(device_, 1, &fence_), "luma denoise reset fence");
        submit_(si, fence_);
        check(vkWaitForFences(device_, 1, &fence_, VK_TRUE, UINT64_MAX), "luma denoise wait");
    };

    try {
        check(vkResetDescriptorPool(device_, descriptorPool_, 0), "luma denoise reset pool");
        const std::array<float, 3> bandGain = computeBandGains();
        const float donorGain = std::clamp(params.donorExposureGain, 0.05f, 20.0f);
        const float donorSlope = params.slopeD * donorGain;
        const float donorOffset = params.offsetD * donorGain * donorGain;
        const float fv50 = flatVstVar(params.slope50, params.offset50, 0.05f);
        const float fvD = flatVstVar(donorSlope, donorOffset, 0.05f);
        std::array<float, 3> varN{}, varND{};
        for (int i = 0; i < 3; ++i) {
            varN[i] = bandGain[i] * fv50;
            varND[i] = bandGain[i] * fvD;
        }
        const float tLow = std::max(0.1f, params.tLow);
        const float tHigh = std::max(tLow + 0.25f, params.tHigh);
        // ---- Donor (DCG prior): VST luma, 3-level pyramid, band energies at levels 0 and 1 ----
        Img& td = create(DW, DH);
        Img& D1 = create(DW / 2, DH / 2);
        Img& D2 = create(DW / 4, DH / 4);
        Img& C0 = create(DW, DH);
        Img& EC0 = create(DW, DH);
        Img& C1 = create(DW / 2, DH / 2);
        Img& EC1 = create(DW / 2, DH / 2);
        beginCommand();
        recordTransition(command_, {}, {td.image, D1.image, D2.image, C0.image, EC0.image, C1.image, EC1.image});
        {
            VstPush push{donorSlope, donorOffset, donorGain};
            dispatch(vstPipeline_, donorView, td.view, td.view, &push, sizeof(push), DW, DH);
            DownPush d1{DW / 2, DH / 2};
            dispatch(downPipeline_, td.view, D1.view, D1.view, &d1, sizeof(d1), DW / 2, DH / 2);
            DownPush d2{DW / 4, DH / 4};
            dispatch(downPipeline_, D1.view, D2.view, D2.view, &d2, sizeof(d2), DW / 4, DH / 4);
            SizePush s0{DW, DH};
            dispatch(bandPipeline_, td.view, D1.view, C0.view, &s0, sizeof(s0), DW, DH);
            dispatch(energyPipeline_, C0.view, EC0.view, EC0.view, &s0, sizeof(s0), DW, DH);
            SizePush s1{DW / 2, DH / 2};
            dispatch(bandPipeline_, D1.view, D2.view, C1.view, &s1, sizeof(s1), DW / 2, DH / 2);
            dispatch(energyPipeline_, C1.view, EC1.view, EC1.view, &s1, sizeof(s1), DW / 2, DH / 2);
        }
        submitAndWait();
        destroyImage(td);
        destroyImage(D1);
        destroyImage(D2);
        destroyImage(C0);
        destroyImage(C1);

        // ---- Full-size luma: VST, pyramid, bands, per-band Wiener gain, reconstruction ----
        Img& t = create(W, H);
        Img& L1 = create(W / 2, H / 2);
        Img& L2 = create(W / 4, H / 4);
        Img& L3 = create(W / 8, H / 8);
        Img& B0 = create(W, H);
        Img& B1 = create(W / 2, H / 2);
        Img& B2 = create(W / 4, H / 4);
        beginCommand();
        recordTransition(command_, {}, {t.image, L1.image, L2.image, L3.image, B0.image, B1.image, B2.image});
        {
            VstPush push{params.slope50, params.offset50, 1.0f};
            dispatch(vstPipeline_, rgbView, t.view, t.view, &push, sizeof(push), W, H);
            DownPush d1{W / 2, H / 2};
            dispatch(downPipeline_, t.view, L1.view, L1.view, &d1, sizeof(d1), W / 2, H / 2);
            DownPush d2{W / 4, H / 4};
            dispatch(downPipeline_, L1.view, L2.view, L2.view, &d2, sizeof(d2), W / 4, H / 4);
            DownPush d3{W / 8, H / 8};
            dispatch(downPipeline_, L2.view, L3.view, L3.view, &d3, sizeof(d3), W / 8, H / 8);
            SizePush s0{W, H};
            dispatch(bandPipeline_, t.view, L1.view, B0.view, &s0, sizeof(s0), W, H);
            SizePush s1{W / 2, H / 2};
            dispatch(bandPipeline_, L1.view, L2.view, B1.view, &s1, sizeof(s1), W / 2, H / 2);
            SizePush s2{W / 4, H / 4};
            dispatch(bandPipeline_, L2.view, L3.view, B2.view, &s2, sizeof(s2), W / 4, H / 4);
            // Coring and multiplied bands; the outputs reuse the VST/level buffers no longer needed.
            AlphaPush a0{W, H, DW, DH, 1u, varN[0], varND[0], tLow, tHigh};
            dispatch(alphaPipeline_, B0.view, EC0.view, t.view, &a0, sizeof(a0), W, H);
            AlphaPush a1{W / 2, H / 2, DW, DH, 0u, varN[1], varND[0], tLow, tHigh};
            dispatch(alphaPipeline_, B1.view, EC0.view, L1.view, &a1, sizeof(a1), W / 2, H / 2);
            AlphaPush a2{W / 4, H / 4, DW / 2, DH / 2, 0u, varN[2], varND[1], tLow, tHigh};
            dispatch(alphaPipeline_, B2.view, EC1.view, L2.view, &a2, sizeof(a2), W / 4, H / 4);
            // Reconstruction: out = up(coarse) + gated band, coarse-to-fine, in place on the band buffers.
            SizePush u2{W / 4, H / 4};
            dispatch(upAddPipeline_, L3.view, L2.view, L2.view, &u2, sizeof(u2), W / 4, H / 4);
            SizePush u1{W / 2, H / 2};
            dispatch(upAddPipeline_, L2.view, L1.view, L1.view, &u1, sizeof(u1), W / 2, H / 2);
            SizePush u0{W, H};
            dispatch(upAddPipeline_, L1.view, t.view, t.view, &u0, sizeof(u0), W, H);
            // Commit: inverse VST delta added equally to R,G,B of the RGB image (in place).
            CommitPush inv{params.slope50, params.offset50};
            dispatch(commitPipeline_, rgbView, t.view, rgbView, &inv, sizeof(inv), W, H);
        }
        submitAndWait();
        cleanup();
        return true;
    } catch (const std::exception& e) {
        LOGE("LUMA_DENOISE_FAIL %s", e.what());
        cleanup();
        return false;
    }
}

void LumaDenoiseGpu::reset() noexcept {
    if (!device_) return;
    for (VkPipeline* p : {&vstPipeline_, &downPipeline_, &bandPipeline_, &energyPipeline_, &alphaPipeline_,
                          &upAddPipeline_, &commitPipeline_})
        if (*p) vkDestroyPipeline(device_, *p, nullptr);
    if (pipelineLayout_) vkDestroyPipelineLayout(device_, pipelineLayout_, nullptr);
    if (descriptorLayout_) vkDestroyDescriptorSetLayout(device_, descriptorLayout_, nullptr);
    if (descriptorPool_) vkDestroyDescriptorPool(device_, descriptorPool_, nullptr);
    if (commandPool_) vkDestroyCommandPool(device_, commandPool_, nullptr);
    if (fence_) vkDestroyFence(device_, fence_, nullptr);
    vstPipeline_ = downPipeline_ = bandPipeline_ = energyPipeline_ = alphaPipeline_ = upAddPipeline_ = commitPipeline_ =
        VK_NULL_HANDLE;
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
