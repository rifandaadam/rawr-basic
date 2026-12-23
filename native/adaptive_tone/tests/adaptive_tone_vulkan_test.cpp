// Host Vulkan validation for adaptive_tone: the pre-fusion scene-key curve
// against a CPU mirror (tonemap/AdaptiveTone.h).
#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>

#include "adaptive_tone/AdaptiveTone.h"
#include "tonemap/AdaptiveTone.h"
#include "vk_test_common.hpp"

namespace {
using namespace rawr::adaptive_tone;

std::uint16_t toHalf(float f) {
    std::uint32_t x;
    std::memcpy(&x, &f, 4);
    const std::uint32_t sign = (x >> 16) & 0x8000u;
    int e = int((x >> 23) & 0xffu) - 127 + 15;
    std::uint32_t m = x & 0x7fffffu;
    if (e <= 0) return std::uint16_t(sign);
    if (e >= 31) return std::uint16_t(sign | 0x7c00u);
    return std::uint16_t(sign | (std::uint32_t(e) << 10) | ((m + 0x1000u) >> 13));
}
}  // namespace

int main() {
    const int w = 256, h = 128;
    // Scene-linear gradient spanning the toe/peak/shoulder.
    std::vector<float> scene(std::size_t(w) * h * 4);
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            const float ev = -6.0f + 8.0f * x / w;
            const float v = std::exp2(ev);
            float* px = &scene[(std::size_t(y) * w + x) * 4];
            px[0] = v * 0.9f;
            px[1] = v;
            px[2] = v * 1.1f;
            px[3] = 1.0f;
        }
    std::vector<std::uint16_t> halfs(scene.size());
    std::vector<float> quantized(scene.size());
    for (std::size_t k = 0; k < scene.size(); ++k) {
        halfs[k] = toHalf(scene[k]);
        quantized[k] = vktest::halfToFloat(halfs[k]);
    }
    const VkDeviceSize bytes = halfs.size() * 2;
    auto c = vktest::ctx();
    auto staging = vktest::mkBuf(c.pd, c.dev, bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                 VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    void* mapped = nullptr;
    vktest::ck(vkMapMemory(c.dev, staging.m, 0, bytes, 0, &mapped), "map");
    std::memcpy(mapped, halfs.data(), bytes);
    auto image = vktest::mkImg(c.pd, c.dev, w, h, VK_FORMAT_R16G16B16A16_SFLOAT,
                               VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT);

    VkCommandPoolCreateInfo pi{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pi.queueFamilyIndex = c.qf;
    VkCommandPool pool;
    vktest::ck(vkCreateCommandPool(c.dev, &pi, nullptr, &pool), "pool");
    VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    ai.commandPool = pool;
    ai.commandBufferCount = 1;
    VkCommandBuffer cmd;
    vktest::ck(vkAllocateCommandBuffers(c.dev, &ai, &cmd), "cmd");

    RecordInfo info{};
    info.commandBuffer = cmd;
    info.width = w;
    info.height = h;
    info.targets[0] = {image.i, image.v};
    info.targetCount = 1;
    info.aePostGain = 4.0f;
    info.liftEv = 2.0f;
    info.keyEv = -5.0f;
    info.highlightEv = -0.5f;
    {
        AdaptiveToneProcessor processor({c.pd, c.dev, c.qf}, 1);
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        vkBeginCommandBuffer(cmd, &bi);
        VkImageMemoryBarrier toDst{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        toDst.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        toDst.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        toDst.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        toDst.srcQueueFamilyIndex = toDst.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        toDst.image = image.i;
        toDst.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
                             nullptr, 1, &toDst);
        VkBufferImageCopy copy{};
        copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        copy.imageExtent = {std::uint32_t(w), std::uint32_t(h), 1};
        vkCmdCopyBufferToImage(cmd, staging.b, image.i, VK_IMAGE_LAYOUT_GENERAL, 1, &copy);
        VkImageMemoryBarrier ready = toDst;
        ready.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        ready.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
        ready.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 0,
                             nullptr, 1, &ready);
        RecordInfo bad = info;
        bad.liftEv = 0.0f;
        assert(!processor.record(bad));  // identity records nothing
        assert(processor.record(info));
        vkCmdCopyImageToBuffer(cmd, image.i, VK_IMAGE_LAYOUT_GENERAL, staging.b, 1, &copy);
        vkEndCommandBuffer(cmd);
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        si.commandBufferCount = 1;
        si.pCommandBuffers = &cmd;
        vktest::ck(vkQueueSubmit(c.q, 1, &si, VK_NULL_HANDLE), "submit");
        vktest::ck(vkQueueWaitIdle(c.q), "wait");
    }
    std::vector<std::uint16_t> outHalf(halfs.size());
    std::memcpy(outHalf.data(), mapped, bytes);
    const tonemap::AdaptiveToneParams p{info.liftEv, info.keyEv, info.highlightEv};
    double maxErr = 0;
    double lifted = 0, flat = 0;
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            const std::size_t k = (std::size_t(y) * w + x) * 4;
            const float expectedGain = tonemap::adaptiveToneGain(quantized[k + 1] * info.aePostGain, p);
            for (int ch = 0; ch < 3; ++ch) {
                const float gpu = vktest::halfToFloat(outHalf[k + ch]);
                const float expected = quantized[k + ch] * expectedGain;
                maxErr = std::max(maxErr, double(std::abs(gpu - expected)));
            }
            const float gpuGain = vktest::halfToFloat(outHalf[k + 1]) / std::max(quantized[k + 1], 1e-6f);
            if (gpuGain > 1.01f) ++lifted;
            if (std::abs(gpuGain - 1.0f) < 0.01f) ++flat;
        }
    std::printf("adaptive_tone: max abs err vs CPU %.5f, lifted %.1f%%, identity %.1f%%\n", maxErr,
                100.0 * lifted / (w * h), 100.0 * flat / (w * h));
    assert(maxErr < 0.01);
    assert(lifted > 0.1 * w * h);   // the curve lifts some of the scene
    assert(flat > 0.1 * w * h);     // and leaves above-highlight / below-toe alone
    vkDestroyCommandPool(c.dev, pool, nullptr);
    vktest::delImg(c.dev, image);
    vktest::delBuf(c.dev, staging);
    vktest::delCtx(c);
    std::puts("adaptive_tone_vulkan_test OK");
    return 0;
}
