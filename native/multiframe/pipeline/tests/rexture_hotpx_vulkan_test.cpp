// Regression: raw hot-pixel suppression (vkdt hotpx) in the Rexture burst coordinator.
// The heal pass must be recorded inside the chunk that begins the command buffer; a
// dispatch recorded outside the recording state crashes the Adreno driver. Here we
// also check that the heal actually repairs a hot pixel in the reference frame before
// the merge reads it (output at the hot site comes out near the background).
#include <rawr/raw_gpu_pipeline/AndroidBurstCoordinator.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <vector>

#include "vk_test_common.hpp"

namespace {
using namespace rawr::raw_gpu_pipeline;

constexpr std::uint32_t W = 512, H = 512;
constexpr float kBlack = 64.0f, kWhite = 4095.0f;

struct Gpu {
    vktest::Ctx c = vktest::ctx();
    Gpu() = default;
};

vktest::Img uploadRaw(const vktest::Ctx& c, const std::vector<std::uint16_t>& raw) {
    const auto usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    auto img = vktest::mkImg(c.pd, c.dev, W, H, VK_FORMAT_R16_UINT, usage);
    const VkDeviceSize bytes = VkDeviceSize(W) * H * 2;
    auto staging = vktest::mkBuf(c.pd, c.dev, bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                                 VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    void* mapped = nullptr;
    vktest::ck(vkMapMemory(c.dev, staging.m, 0, bytes, 0, &mapped), "map");
    std::memcpy(mapped, raw.data(), bytes);
    vkUnmapMemory(c.dev, staging.m);
    VkCommandPoolCreateInfo pi{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pi.queueFamilyIndex = c.qf;
    VkCommandPool pool{};
    vktest::ck(vkCreateCommandPool(c.dev, &pi, nullptr, &pool), "pool");
    VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    ai.commandPool = pool;
    ai.commandBufferCount = 1;
    VkCommandBuffer cmd{};
    vktest::ck(vkAllocateCommandBuffers(c.dev, &ai, &cmd), "cmd");
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vktest::ck(vkBeginCommandBuffer(cmd, &bi), "begin");
    VkImageMemoryBarrier toDst{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    toDst.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    toDst.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    toDst.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    toDst.srcQueueFamilyIndex = toDst.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    toDst.image = img.i;
    toDst.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
                         nullptr, 1, &toDst);
    VkBufferImageCopy region{};
    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.imageExtent = {W, H, 1};
    vkCmdCopyBufferToImage(cmd, staging.b, img.i, VK_IMAGE_LAYOUT_GENERAL, 1, &region);
    VkImageMemoryBarrier ready = toDst;
    ready.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    ready.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    ready.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 0,
                         nullptr, 1, &ready);
    vktest::ck(vkEndCommandBuffer(cmd), "end");
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cmd;
    vktest::ck(vkQueueSubmit(c.q, 1, &si, VK_NULL_HANDLE), "submit");
    vktest::ck(vkQueueWaitIdle(c.q), "wait");
    vkDestroyCommandPool(c.dev, pool, nullptr);
    vktest::delBuf(c.dev, staging);
    return img;
}

// Grey background with a deterministic pattern; one hot pixel at (128,128) in the reference.
std::vector<std::uint16_t> makeRaw(bool hot) {
    std::vector<std::uint16_t> raw(W * H);
    for (std::uint32_t y = 0; y < H; ++y)
        for (std::uint32_t x = 0; x < W; ++x) {
            const int phase = (y & 1u) * 2 + (x & 1u);
            const float base = phase == 0 ? 0.20f : phase == 3 ? 0.18f : 0.22f;
            const float v = base + 0.01f * float((x * 7 + y * 13) % 5);
            raw[std::size_t(y) * W + x] = std::uint16_t(std::lround(kBlack + v * (kWhite - kBlack)));
        }
    if (hot)
        raw[std::size_t(256) * W + 256] = std::uint16_t(std::lround(kBlack + 0.95f * (kWhite - kBlack)));
    return raw;
}

void readOutputPixel(const vktest::Ctx& c, VkImage image, std::uint32_t x, std::uint32_t y, float out[3]) {
    const VkDeviceSize rowBytes = VkDeviceSize(W) * 8;
    auto staging = vktest::mkBuf(c.pd, c.dev, rowBytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                 VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    VkCommandPoolCreateInfo pi{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pi.queueFamilyIndex = c.qf;
    VkCommandPool pool{};
    vktest::ck(vkCreateCommandPool(c.dev, &pi, nullptr, &pool), "pool");
    VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    ai.commandPool = pool;
    ai.commandBufferCount = 1;
    VkCommandBuffer cmd{};
    vktest::ck(vkAllocateCommandBuffers(c.dev, &ai, &cmd), "cmd");
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    VkCommandBufferBeginInfo b2{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    (void)bi;
    vktest::ck(vkBeginCommandBuffer(cmd, &b2), "begin");
    VkBufferImageCopy region{};
    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.imageOffset = {0, std::int32_t(y), 0};
    region.imageExtent = {W, 1, 1};
    vkCmdCopyImageToBuffer(cmd, image, VK_IMAGE_LAYOUT_GENERAL, staging.b, 1, &region);
    vktest::ck(vkEndCommandBuffer(cmd), "end");
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cmd;
    vktest::ck(vkQueueSubmit(c.q, 1, &si, VK_NULL_HANDLE), "submit");
    vktest::ck(vkQueueWaitIdle(c.q), "wait");
    void* mapped = nullptr;
    vktest::ck(vkMapMemory(c.dev, staging.m, 0, VK_WHOLE_SIZE, 0, &mapped), "map");
    const auto* row = static_cast<const std::uint16_t*>(mapped) + std::size_t(x) * 4;
    for (int ch = 0; ch < 3; ++ch) out[ch] = vktest::halfToFloat(row[ch]);
    vkUnmapMemory(c.dev, staging.m);
    vkDestroyCommandPool(c.dev, pool, nullptr);
    vktest::delBuf(c.dev, staging);
}

struct RunOut {
    std::vector<float> site;  // RGB at (128,128) in linear_output
};

RunOut runBurst(Gpu& gpu, const std::vector<std::uint16_t>& refRaw, const std::vector<std::uint16_t>& compRaw,
                bool hotPx) {
    auto& c = gpu.c;
    auto refImg = uploadRaw(c, refRaw);
    auto compImg = uploadRaw(c, compRaw);
    struct ImgOwned {
        vktest::Ctx* c;
        vktest::Img* img;
        ~ImgOwned() {
            vkDeviceWaitIdle(c->dev);
            vktest::delImg(c->dev, *img);
        }
    } ownRef{&c, &refImg}, ownComp{&c, &compImg};

    auto submit = [&c](const VkSubmitInfo& si, VkFence fence) {
        vktest::ck(vkQueueSubmit(c.q, 1, &si, fence), "coordinator submit");
    };
    rawr::raw_merge_common::Config merge{};
    merge.cfa = rawr::raw_merge_common::CfaPattern::RGGB;
    merge.estimateNoiseFromBurst = false;
    merge.rawHotPxEnabled = hotPx;
    merge.rawHotPxNoise = 0.012f;
    merge.rawHotPxSigma = 4.0f;
    rawr::raw_merge_hdrplus_gpu::Config hdrplus{};
    AndroidBurstCoordinator coordinator;
    coordinator.setRextureDetailRestore(false);  // keep the run light: no detail fit pass
    coordinator.setRextureMovingRestore(false);
    coordinator.initialize(c.pd, c.dev, c.qf, submit, W, H, {}, merge, MergeAlgorithm::Rexture, hdrplus);

    auto makeFrame = [&](vktest::Img& img, std::uint64_t id) {
        BurstFrame f{};
        f.raw.ref = {id, id * 1000, W, H};
        f.raw.image = img.i;
        f.raw.view = img.v;
        f.raw.format = VK_FORMAT_R16_UINT;
        f.parameters.normalization.blackByPhase = {kBlack, kBlack, kBlack, kBlack};
        f.parameters.normalization.whiteLevel = kWhite;
        f.parameters.whiteBalance = {1.0f, 1.0f, 1.0f};
        f.exposure = 1.0f;
        return f;
    };
    std::vector<BurstFrame> frames{makeFrame(refImg, 1), makeFrame(compImg, 2)};

    auto result = coordinator.run(frames, 0, {}, {}, false);
    vktest::ck(vkDeviceWaitIdle(c.dev), "idle");

    RunOut out;
    out.site.resize(3);
    readOutputPixel(c, result.output, 256, 256, out.site.data());
    return out;
}
}  // namespace

int main() {
    Gpu gpu;
    const auto refHot = makeRaw(true);
    const auto compPlain = makeRaw(false);
    const auto refNoHot = makeRaw(false);

    // Without hot-pixel suppression the stuck pixel stays bright in the merge.
    const auto off = runBurst(gpu, refHot, compPlain, false);
    // With hot-pixel suppression the reference's hot pixel is repaired before the merge reads it.
    const auto on = runBurst(gpu, refHot, compPlain, true);
    const auto clean = runBurst(gpu, refNoHot, compPlain, false);

    const float cleanLuma = (clean.site[0] + clean.site[1] + clean.site[2]) / 3.0f;
    const float offLuma = (off.site[0] + off.site[1] + off.site[2]) / 3.0f;
    const float onLuma = (on.site[0] + on.site[1] + on.site[2]) / 3.0f;
    std::printf("hotpx rexture: clean=%.4f off=%.4f on=%.4f\n", cleanLuma, offLuma, onLuma);
    // The hot pixel must not dominate when the heal pass is on.
    if (!(offLuma > cleanLuma * 1.3f)) {
        std::fprintf(stderr, "expected the hot pixel to show without suppression (off=%.4f clean=%.4f)\n", offLuma,
                     cleanLuma);
        return 1;
    }
    if (!(onLuma < cleanLuma * 1.15f)) {
        std::fprintf(stderr, "hot pixel was not suppressed (on=%.4f clean=%.4f off=%.4f)\n", onLuma, cleanLuma,
                     offLuma);
        return 1;
    }
    std::puts("rexture_hotpx_vulkan_test OK");
    return 0;
}
