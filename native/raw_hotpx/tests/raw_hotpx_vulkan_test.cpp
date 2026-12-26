// Host Vulkan validation for raw_hotpx: the standalone r16ui pass against the
// CPU reference (raw_hotpx/HotPixel.h), for all four Bayer CFA orders.
#include <algorithm>
#include <array>
#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

#include "raw_hotpx/HotPixel.h"
#include "vk_test_common.hpp"

namespace {
using namespace rawr::raw_hotpx;

constexpr uint32_t kW = 64, kH = 64;
constexpr float kBlack = 64.0f, kWhite = 4095.0f;
constexpr float kInvRange = 1.0f / (kWhite - kBlack);

std::vector<uint16_t> makeRaw(uint32_t cfa) {
    std::vector<uint16_t> raw(kW * kH);
    for (uint32_t y = 0; y < kH; ++y)
        for (uint32_t x = 0; x < kW; ++x) {
            const int label = phaseLabel(cfa, static_cast<int>(((y & 1u) << 1) | (x & 1u)));
            const float base = label == 0 ? 0.20f : label == 3 ? 0.18f : 0.22f;
            const float v = base + 0.004f * float((x * 7 + y * 3) % 5);
            raw[static_cast<size_t>(y) * kW + x] = static_cast<uint16_t>(std::lround(kBlack + v / kInvRange));
        }
    // Hot pixels: singles and a same-colour pair 2 apart (cross-colour pair is
    // kept by the algorithm as a real light).
    auto set = [&](uint32_t x, uint32_t y, float normalized) {
        raw[static_cast<size_t>(y) * kW + x] = static_cast<uint16_t>(std::lround(kBlack + normalized / kInvRange));
    };
    set(31, 29, 0.9f);
    set(30, 34, 0.9f);
    set(32, 34, 0.9f);
    return raw;
}

std::vector<float> normalizedFromRaw(const std::vector<uint16_t>& raw, uint32_t cfa) {
    std::vector<float> out(raw.size());
    for (uint32_t y = 0; y < kH; ++y)
        for (uint32_t x = 0; x < kW; ++x) {
            const int label = phaseLabel(cfa, static_cast<int>(((y & 1u) << 1) | (x & 1u)));
            out[static_cast<size_t>(y) * kW + x] =
                std::clamp((float(raw[static_cast<size_t>(y) * kW + x]) - kBlack) * kInvRange, 0.0f, 1.0f);
        }
    return out;
}

}  // namespace

int main() {
    auto c = vktest::ctx();
    VkCommandPoolCreateInfo pi{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pi.queueFamilyIndex = c.qf;
    pi.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    VkCommandPool pool;
    vktest::ck(vkCreateCommandPool(c.dev, &pi, nullptr, &pool), "pool");
    VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    ai.commandPool = pool;
    ai.commandBufferCount = 1;
    VkCommandBuffer cmd;
    vktest::ck(vkAllocateCommandBuffers(c.dev, &ai, &cmd), "cmd");

    const VkDeviceSize bytes = VkDeviceSize(kW) * kH * 2;
    auto staging = vktest::mkBuf(c.pd, c.dev, bytes,
                                 VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                 VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    void* mapped = nullptr;
    vktest::ck(vkMapMemory(c.dev, staging.m, 0, bytes, 0, &mapped), "map");

    Params params;
    params.enabled = true;
    params.noise = kDefaultNoise;
    params.sigma = kDefaultSigma;

    {
    HotPixelProcessor processor({c.pd, c.dev, c.qf}, 1);

    for (uint32_t cfa = 0; cfa < 4; ++cfa) {
        const auto raw = makeRaw(cfa);
        const auto normalized = normalizedFromRaw(raw, cfa);
        std::vector<float> cpuNorm(normalized.size());
        const size_t cpuReplaced = suppressCpu(normalized.data(), cpuNorm.data(), kW, kH, cfa, params, {});

        auto inImg = vktest::mkImg(c.pd, c.dev, kW, kH, VK_FORMAT_R16_UINT,
                                   VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT);
        auto outImg = vktest::mkImg(c.pd, c.dev, kW, kH, VK_FORMAT_R16_UINT,
                                    VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);

        std::memcpy(mapped, raw.data(), bytes);
        vktest::ck(vkResetCommandBuffer(cmd, 0), "reset cmd");
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        vktest::ck(vkBeginCommandBuffer(cmd, &bi), "begin");
        VkImageMemoryBarrier toDst{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        toDst.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        toDst.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        toDst.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        toDst.srcQueueFamilyIndex = toDst.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        toDst.image = inImg.i;
        toDst.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
                             nullptr, 1, &toDst);
        VkBufferImageCopy copy{};
        copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        copy.imageExtent = {kW, kH, 1};
        vkCmdCopyBufferToImage(cmd, staging.b, inImg.i, VK_IMAGE_LAYOUT_GENERAL, 1, &copy);
        VkImageMemoryBarrier ready = toDst;
        ready.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        ready.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        ready.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 0,
                             nullptr, 1, &ready);
        VkImageMemoryBarrier outReady = toDst;
        outReady.image = outImg.i;
        outReady.dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        outReady.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0,
                             nullptr, 0, nullptr, 1, &outReady);

        RecordInfo info;
        info.commandBuffer = cmd;
        info.inputView = inImg.v;
        info.outputView = outImg.v;
        info.outputImage = outImg.i;
        info.width = kW;
        info.height = kH;
        info.cfa = cfa;
        info.black = {kBlack, kBlack, kBlack, kBlack};
        info.invRange = {kInvRange, kInvRange, kInvRange, kInvRange};
        info.params = params;
        assert(processor.record(info));

        VkImageMemoryBarrier toSrc{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        toSrc.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        toSrc.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        toSrc.oldLayout = toSrc.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        toSrc.srcQueueFamilyIndex = toSrc.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        toSrc.image = outImg.i;
        toSrc.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr,
                             0, nullptr, 1, &toSrc);
        vkCmdCopyImageToBuffer(cmd, outImg.i, VK_IMAGE_LAYOUT_GENERAL, staging.b, 1, &copy);
        vktest::ck(vkEndCommandBuffer(cmd), "end");
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        si.commandBufferCount = 1;
        si.pCommandBuffers = &cmd;
        vktest::ck(vkQueueSubmit(c.q, 1, &si, VK_NULL_HANDLE), "submit");
        vktest::ck(vkQueueWaitIdle(c.q), "wait");

        std::vector<uint16_t> gpuOut(kW * kH);
        std::memcpy(gpuOut.data(), mapped, bytes);

        double maxErr = 0.0;
        size_t mismatched = 0;
        for (uint32_t y = 0; y < kH; ++y)
            for (uint32_t x = 0; x < kW; ++x) {
                const size_t k = static_cast<size_t>(y) * kW + x;
                const int label = phaseLabel(cfa, static_cast<int>(((y & 1u) << 1) | (x & 1u)));
                // CPU reference back to raw codes (clamped, rounded as the shader does).
                const float cpuNormOut = cpuNorm[k];
                const float code = kBlack + cpuNormOut / kInvRange;
                const uint16_t expected = static_cast<uint16_t>(std::clamp(std::lround(code), 0l, 65535l));
                // Unreplaced sites keep the exact input raw code.
                const uint16_t expectedExact =
                    (cpuNormOut == normalized[k]) ? raw[k] : expected;
                const double err = std::abs(double(gpuOut[k]) - double(expectedExact));
                maxErr = std::max(maxErr, err);
                if (gpuOut[k] != expectedExact) ++mismatched;
            }
        std::printf("raw_hotpx cfa=%u: cpu replaced=%zu / %u, gpu mismatches=%zu, max code err=%.1f\n", cfa,
                    cpuReplaced, kW * kH, mismatched, maxErr);
        assert(cpuReplaced >= 3);  // single + same-colour pair
        assert(maxErr <= 1.0);

        // Disabled pass records nothing.
        info.params.enabled = false;
        assert(!processor.record(info));

        vktest::delImg(c.dev, inImg);
        vktest::delImg(c.dev, outImg);
    }
    }  // processor destroyed before the device

    vkDestroyCommandPool(c.dev, pool, nullptr);
    vktest::delBuf(c.dev, staging);
    vktest::delCtx(c);
    std::puts("raw_hotpx_vulkan_test OK");
    return 0;
}
