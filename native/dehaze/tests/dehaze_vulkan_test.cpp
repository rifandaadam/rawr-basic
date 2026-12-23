// Host Vulkan validation for dehaze: dark-channel prior + two-input WGIF
// transmission against a CPU mirror of the same algorithm.
#include <algorithm>
#include <array>
#include <cassert>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>

#include "dehaze/Dehaze.h"
#include "vk_test_common.hpp"

namespace {
using namespace rawr::dehaze;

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

float luma(const float* rgb) { return 0.2126f * rgb[0] + 0.7152f * rgb[1] + 0.0722f * rgb[2]; }

std::vector<float> reference(const std::vector<float>& rgba, int w, int h, const Params& p) {
    const int f = 4;
    const int bw = std::max(1, (w + f - 1) / f), bh = std::max(1, (h + f - 1) / f);
    const float A[3] = {std::max(p.haze[0], 1e-3f), std::max(p.haze[1], 1e-3f), std::max(p.haze[2], 1e-3f)};
    // base: (I, dark) per 4x4 block
    std::vector<float> base(std::size_t(bw) * bh * 2, 0.0f);
    for (int by = 0; by < bh; ++by)
        for (int bx = 0; bx < bw; ++bx) {
            double sl = 0; float dark = 1e9f; int n = 0;
            for (int y = by * f; y < std::min(h, (by + 1) * f); ++y)
                for (int x = bx * f; x < std::min(w, (bx + 1) * f); ++x, ++n) {
                    const float* px = &rgba[(std::size_t(y) * w + x) * 4];
                    sl += std::max(luma(px), 0.0f);
                    dark = std::min(dark, std::min(px[0] / A[0], std::min(px[1] / A[1], px[2] / A[2])));
                }
            n = std::max(n, 1);
            base[(std::size_t(by) * bw + bx) * 2] = float(sl / n);
            base[(std::size_t(by) * bw + bx) * 2 + 1] = dark;
        }
    // separable min filter, radius minR
    const int minR = std::min(4, std::max(1, std::min(bw, bh) / 4));
    const auto minFilter = [&](bool horiz) {
        std::vector<float> out(base.size(), 0.0f);
        for (int y = 0; y < bh; ++y)
            for (int x = 0; x < bw; ++x) {
                float dark = 1e9f;
                for (int i = -minR; i <= minR; ++i) {
                    const int sx = std::clamp(x + (horiz ? i : 0), 0, bw - 1);
                    const int sy = std::clamp(y + (horiz ? 0 : i), 0, bh - 1);
                    dark = std::min(dark, base[(std::size_t(sy) * bw + sx) * 2 + 1]);
                }
                out[(std::size_t(y) * bw + x) * 2] = base[(std::size_t(y) * bw + x) * 2];
                out[(std::size_t(y) * bw + x) * 2 + 1] = dark;
            }
        base = std::move(out);
    };
    minFilter(true);
    minFilter(false);
    // transmission + moments (I, I^2, t, I*t)
    std::vector<float> mom(std::size_t(bw) * bh * 4, 0.0f);
    for (int y = 0; y < bh; ++y)
        for (int x = 0; x < bw; ++x) {
            const float I = base[(std::size_t(y) * bw + x) * 2];
            const float tRaw = std::clamp(1.0f - p.strength * base[(std::size_t(y) * bw + x) * 2 + 1], p.t0, 1.0f);
            float* m = &mom[(std::size_t(y) * bw + x) * 4];
            m[0] = I; m[1] = I * I; m[2] = tRaw; m[3] = I * tRaw;
        }
    const int blurR = std::clamp(int(std::lround(p.radius * bw)), 1, 128);
    const auto blur2 = [&](std::vector<float>& img, int radius, bool horiz, bool vert) {
        std::vector<float> out(img.size(), 0.0f);
        for (int y = 0; y < bh; ++y)
            for (int x = 0; x < bw; ++x) {
                double s0 = 0, s1 = 0, s2 = 0, s3 = 0; int n = 0;
                for (int i = -radius; i <= radius; ++i) {
                    const int sx = std::clamp(x + (horiz ? i : 0), 0, bw - 1);
                    const int sy = std::clamp(y + (vert ? i : 0), 0, bh - 1);
                    const float* m = &img[(std::size_t(sy) * bw + sx) * 4];
                    s0 += m[0]; s1 += m[1]; s2 += m[2]; s3 += m[3]; ++n;
                }
                float* o = &out[(std::size_t(y) * bw + x) * 4];
                o[0] = float(s0 / n); o[1] = float(s1 / n); o[2] = float(s2 / n); o[3] = float(s3 / n);
            }
        img = std::move(out);
    };
    blur2(mom, blurR, true, false);
    blur2(mom, blurR, false, true);
    // WGIF weight normalization C
    constexpr float kE = 1e-6f;
    double sumInv = 0.0;
    for (std::size_t i = 0; i < std::size_t(bw) * bh; ++i) {
        const float meanI = mom[i * 4];
        const float var = std::max(mom[i * 4 + 1] - meanI * meanI, 0.0f);
        sumInv += 1.0 / double(var + kE);
    }
    const float C = float(sumInv / double(bw * bh));
    // ab (two-input WGIF)
    std::vector<float> ab(std::size_t(bw) * bh * 2, 0.0f);
    for (std::size_t i = 0; i < std::size_t(bw) * bh; ++i) {
        const float meanI = mom[i * 4], meanI2 = mom[i * 4 + 1], meanP = mom[i * 4 + 2], meanIP = mom[i * 4 + 3];
        const float var = std::max(meanI2 - meanI * meanI, 0.0f);
        const float cov = meanIP - meanI * meanP;
        const float gamma = std::max((var + kE) * C, 1e-6f);
        const float a = std::clamp(cov / (var + 1e-8f + p.edges * p.edges / gamma), -5.0f, 5.0f);
        ab[i * 2] = a;
        ab[i * 2 + 1] = meanP - a * meanI;
    }
    const auto blurAB = [&](int radius, bool horiz) {
        std::vector<float> out(ab.size(), 0.0f);
        for (int y = 0; y < bh; ++y)
            for (int x = 0; x < bw; ++x) {
                double sa = 0, sb = 0; int n = 0;
                for (int i = -radius; i <= radius; ++i) {
                    const int sx = std::clamp(x + (horiz ? i : 0), 0, bw - 1);
                    const int sy = std::clamp(y + (horiz ? 0 : i), 0, bh - 1);
                    sa += ab[(std::size_t(sy) * bw + sx) * 2];
                    sb += ab[(std::size_t(sy) * bw + sx) * 2 + 1];
                    ++n;
                }
                out[(std::size_t(y) * bw + x) * 2] = float(sa / n);
                out[(std::size_t(y) * bw + x) * 2 + 1] = float(sb / n);
            }
        ab = std::move(out);
    };
    blurAB(blurR, true);
    blurAB(blurR, false);
    const auto sample = [&](float u, float v, int c) {
        const float fx = u * bw - 0.5f, fy = v * bh - 0.5f;
        const int x0 = int(std::floor(fx)), y0 = int(std::floor(fy));
        const float tx = fx - x0, ty = fy - y0;
        const auto get = [&](int x, int y) {
            x = std::clamp(x, 0, bw - 1);
            y = std::clamp(y, 0, bh - 1);
            return ab[(std::size_t(y) * bw + x) * 2 + c];
        };
        return (get(x0, y0) * (1 - tx) + get(x0 + 1, y0) * tx) * (1 - ty) +
               (get(x0, y0 + 1) * (1 - tx) + get(x0 + 1, y0 + 1) * tx) * ty;
    };
    std::vector<float> out = rgba;
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            float* px = &out[(std::size_t(y) * w + x) * 4];
            const float l0 = luma(px);
            const float u = (x + 0.5f) / w, v = (y + 0.5f) / h;
            const float t = std::max(sample(u, v, 0) * l0 + sample(u, v, 1), p.t0);
            for (int c = 0; c < 3; ++c) px[c] = std::max((px[c] - A[c]) / t + A[c], 0.0f);
        }
    return out;
}
}  // namespace

int main() {
    // Gating.
    assert(!active(Params{0.02f, 0.03f, 0.0f, 0.1f, {1, 1, 1}}));
    assert(active(Params{0.02f, 0.03f, 0.5f, 0.1f, {1, 1, 1}}));
    assert(!validParams(Params{0.0f, 0.03f, 0.5f, 0.1f, {1, 1, 1}}));
    assert(!validParams(Params{0.02f, 0.03f, 1.5f, 0.1f, {1, 1, 1}}));

    const int w = 512, h = 384;
    // A hazy scene: bright airlight-ish background, a dark object with an edge.
    std::vector<float> scene(std::size_t(w) * h * 4);
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            float v = 0.75f;  // haze veil
            if (x > w / 3 && x < 2 * w / 3 && y > h / 4 && y < 3 * h / 4) v = 0.12f;  // object
            v *= 1.0f + 0.05f * std::sin(x * 0.5f) * std::sin(y * 0.4f);
            float* px = &scene[(std::size_t(y) * w + x) * 4];
            px[0] = v * 0.95f; px[1] = v; px[2] = v * 1.05f; px[3] = 1.0f;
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
    ai.commandPool = pool; ai.commandBufferCount = 1;
    VkCommandBuffer cmd;
    vktest::ck(vkAllocateCommandBuffers(c.dev, &ai, &cmd), "cmd");
    Params params{};
    params.radius = 0.02f; params.edges = 0.03f; params.strength = 0.8f; params.t0 = 0.1f;
    params.haze = {0.85f, 0.9f, 0.95f};
    {
        DehazeProcessor processor({c.pd, c.dev, c.qf}, 1);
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
        DehazeRecordInfo info{};
        info.commandBuffer = cmd; info.width = w; info.height = h;
        info.measure = {image.i, image.v}; info.targets[0] = {image.i, image.v}; info.targetCount = 1;
        info.params = params;
        DehazeRecordInfo bad = info;
        bad.params.strength = 0.0f;
        assert(!processor.record(bad));  // off records nothing
        assert(processor.record(info));
        vkCmdCopyImageToBuffer(cmd, image.i, VK_IMAGE_LAYOUT_GENERAL, staging.b, 1, &copy);
        vkEndCommandBuffer(cmd);
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        si.commandBufferCount = 1; si.pCommandBuffers = &cmd;
        vktest::ck(vkQueueSubmit(c.q, 1, &si, VK_NULL_HANDLE), "submit");
        vktest::ck(vkQueueWaitIdle(c.q), "wait");
    }
    std::vector<std::uint16_t> outHalf(halfs.size());
    std::memcpy(outHalf.data(), mapped, bytes);
    const auto expected = reference(quantized, w, h, params);
    double maxErr = 0, sumErr = 0;
    double inLuma = 0, outLuma = 0;
    for (std::size_t k = 0; k < scene.size(); k += 4) {
        for (int ch = 0; ch < 3; ++ch) {
            const float gpu = vktest::halfToFloat(outHalf[k + ch]);
            const double err = std::abs(gpu - expected[k + ch]);
            maxErr = std::max(maxErr, err);
            sumErr += err;
        }
        inLuma += luma(&quantized[k]);
        const float o[3] = {vktest::halfToFloat(outHalf[k]), vktest::halfToFloat(outHalf[k + 1]),
                            vktest::halfToFloat(outHalf[k + 2])};
        outLuma += luma(o);
    }
    std::printf("dehaze: max abs err vs CPU %.5f mean %.5f, luma in/out %.4f/%.4f\n", maxErr,
                sumErr / (double(scene.size()) / 4 * 3), inLuma / (w * h), outLuma / (w * h));
    std::fflush(stdout);
    assert(maxErr < 0.05);
    assert(sumErr / (double(scene.size()) / 4 * 3) < 0.002);
    // Haze removal darkens the veil (object stays darker); overall luma drops.
    assert(outLuma / (w * h) < inLuma / (w * h));
    vkDestroyCommandPool(c.dev, pool, nullptr);
    vktest::delImg(c.dev, image);
    vktest::delBuf(c.dev, staging);
    vktest::delCtx(c);
    std::puts("dehaze_vulkan_test OK");
    return 0;
}
